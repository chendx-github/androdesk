package com.androdesk.server;

import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Base64;
import android.util.Log;

/**
 * 剪贴板同步（设备侧）。
 *
 * <p>两条方向：
 * <ul>
 *   <li>设备 → 主机：注册 {@link ClipboardManager.OnPrimaryClipChangedListener}，
 *       任何 App（或系统）改了剪贴板就把它发给主机；</li>
 *   <li>主机 → 设备：`CLIPSET` 命令调用 {@code setPrimaryClip}（等价于"我在手机上复制了这段"），
 *       之后在手机上长按粘贴、或按 Ctrl+V 就能得到主机那边复制的内容。</li>
 * </ul>
 *
 * <p>为什么要一个独立的 HandlerThread，而不是用主线程：
 * 监听回调是在**创建 ClipboardManager 的那个线程的 Looper** 上派发的，而主线程正卡在
 * `accept()` 里等连接 —— 在主线程上建的话回调永远轮不到（表现就是"设备复制了东西，
 * 主机一点反应都没有"）。
 *
 * <p>为什么用 system context（包名换成 com.android.shell）：app_process 里没有 Activity，
 * 剪贴板服务按"调用方包名 ↔ uid"校验；shell(uid 2000) 的 appops 是放行的，
 * 换成 com.android.shell 的 context 才既过校验又不会被当成 android 包拒掉。
 */
final class Clip {

    private static final String TAG = "AdbServer";

    private static ClipboardManager mgr;
    private static HandlerThread thread;
    /** 正在"从主机写入设备"的标志：这次变更的回调要丢掉，否则会把同一段文本又发回主机（回环）。 */
    private static volatile boolean applying;
    /** 上一次真正同步过的文本：避免一模一样的重复广播。 */
    private static String last;
    /** 监听回调是否真的能用：能用就停掉轮询（少读剪贴板 → 少触发 ROM 的"正在读取剪贴板"提示）。 */
    private static volatile boolean listenerWorks;

    /**
     * 仿 scrcpy 的 FakeContext：剪贴板服务在 Android 14 上按
     * `(调用方包名, attributionTag, userId, deviceId)` 做访问校验，而 app_process 里
     * 拿到的系统 Context 是"android 包 + 未知 deviceId"，会被直接拒
     * （实测 SecurityException 抛在 ClipboardService.clipboardAccessAllowed）。
     *
     * 所以要包一层：
     *  · 包名/opPackageName 报 com.android.shell（shell 的 appops 是放行的）；
     *  · getDeviceId() 固定 0 —— 这一条是 Android 14 的关键：默认实现给出非默认屏 id，
     *    校验按"非默认屏"走，登时被拒（scrcpy 的注释也是"@Override to be added on SDK upgrade
     *    for Android 14"）。
     */
    static final class FakeCtx extends android.content.ContextWrapper {
        FakeCtx(Context base) {
            super(base);
        }

        @Override
        public String getPackageName() {
            return "com.android.shell";
        }

        @Override
        public String getOpPackageName() {
            return "com.android.shell";
        }

        public int getDeviceId() {
            return 0;
        }

        @Override
        public Context getApplicationContext() {
            return this;
        }
    }

    /** 在**有 Looper 的线程**上初始化；失败只是没有剪贴板同步，不影响其它功能。 */
    static void init(Context ctx) {
        try {
            thread = new HandlerThread("clip");
            thread.start();
            final Context c = ctx;
            new Handler(thread.getLooper()).post(() -> {
                try {
                    final Context fake = new FakeCtx(c);
                    mgr = (ClipboardManager) fake.getSystemService(Context.CLIPBOARD_SERVICE);
                    if (mgr == null) {
                        Log.w(TAG, "这台设备没有 ClipboardManager，剪贴板不同步");
                        return;
                    }
                    // ClipboardManager 内部拿 mContext 去拼调用方信息：必须换成我们的 FakeCtx，
                    // 否则它用系统 Context（包名 android、deviceId 未知）→ 被剪贴板服务拒掉。
                    try {
                        java.lang.reflect.Field f = mgr.getClass().getDeclaredField("mContext");
                        f.setAccessible(true);
                        f.set(mgr, fake);
                        Log.i(TAG, "clip mContext 已换成 FakeCtx");
                    } catch (Throwable t) {
                        Log.w(TAG, "clip 换 mContext 失败（可能仍能用）", t);
                    }
                    mgr.addPrimaryClipChangedListener(() -> {
                        listenerWorks = true;    // 这个 ROM 的监听是有效的 → 下面停轮询
                        Log.i(TAG, "clip 变更回调触发 applying=" + applying);
                        if (applying) {
                            Log.i(TAG, "clip 变更来自主机自身，跳过回环");
                            return;
                        }
                        final String text = getText();
                        if (text == null || text.isEmpty()) return;
                        if (text.equals(last)) return;
                        last = text;
                        Log.i(TAG, "clip 设备→主机 len=" + text.length());
                        Main.broadcastCtl("CLIP " + b64(text));
                    });
                    Log.i(TAG, "clip 同步就绪（监听 + 轮询兜底）");
                    // ★ 不能只靠监听：实测（emulator API 34，uid 2000）`setPrimaryClip` 之后
                    //   `OnPrimaryClipChangedListener` **一次都不触发** —— 连我们自己写的都不回调
                    //   （权限校验对通知是另一套，静默丢弃）。读取本身是通的（CLIPGET 能读到），
                    //   所以用 700ms 轮询兜底：一次 binder 调用，代价可以忽略，跨 ROM 更稳。
                    final Runnable poll = new Runnable() {
                        @Override
                        public void run() {
                            try {
                                if (!applying) {
                                    String t = getText();
                                    if (t != null && !t.isEmpty() && !t.equals(last)) {
                                        last = t;
                                        Log.i(TAG, "clip 设备→主机 len=" + t.length());
                                        Main.broadcastCtl("CLIP " + b64(t));
                                    }
                                }
                            } catch (Throwable ignore) {
                            }
                            if (thread != null && thread.isAlive() && !listenerWorks) {
                                new Handler(thread.getLooper()).postDelayed(this, 700);
                            } else if (listenerWorks) {
                                Log.i(TAG, "clip 监听有效 → 停掉轮询兜底");
                            }
                        }
                    };
                    new Handler(thread.getLooper()).postDelayed(poll, 700);
                } catch (Throwable t) {
                    Log.w(TAG, "clip 初始化失败", t);
                }
            });
        } catch (Throwable t) {
            Log.w(TAG, "clip 线程起不来", t);
        }
    }

    /** 读设备剪贴板（没有就返回 null）。必须在 clip 线程上调用。 */
    static String getText() {
        try {
            if (mgr == null) return null;
            ClipData d = mgr.getPrimaryClip();
            if (d == null || d.getItemCount() == 0) return null;
            CharSequence cs = d.getItemAt(0).getText();
            return cs == null ? null : cs.toString();
        } catch (Throwable t) {
            Log.w(TAG, "clip 读取失败", t);
            return null;
        }
    }

    /** 主机 → 设备：把这段文本放进设备剪贴板。 */
    static boolean setText(final String text) {
        if (mgr == null) {
            Log.w(TAG, "clip 还没就绪，无法写入设备剪贴板");
            return false;
        }
        final boolean[] ok = {false};
        final Object lock = new Object();
        new Handler(thread.getLooper()).post(() -> {
            try {
                applying = true;
                // 标签用 null：部分 App 会显示"复制自 xxx"，null 就是最干净的
                mgr.setPrimaryClip(ClipData.newPlainText(null, text));
                last = text;
                ok[0] = true;
                Log.i(TAG, "clip 主机→设备 len=" + text.length());
            } catch (Throwable t) {
                Log.w(TAG, "clip 写入失败", t);
            } finally {
                applying = false;
                synchronized (lock) {
                    lock.notifyAll();
                }
            }
        });
        // 等它真的写完（调用方要回 OK/ERR），最多 800ms
        synchronized (lock) {
            try {
                if (!ok[0]) lock.wait(800);
            } catch (InterruptedException ignore) {
            }
        }
        return ok[0];
    }

    /** 读当前文本（同步等结果，给 CLIPGET 用）。 */
    static String getTextSync() {
        if (thread == null) return null;
        final String[] out = {null};
        final Object lock = new Object();
        new Handler(thread.getLooper()).post(() -> {
            out[0] = getText();
            synchronized (lock) {
                lock.notifyAll();
            }
        });
        synchronized (lock) {
            try {
                lock.wait(600);
            } catch (InterruptedException ignore) {
            }
        }
        return out[0];
    }

    static String b64(String s) {
        return Base64.encodeToString(s.getBytes(java.nio.charset.StandardCharsets.UTF_8),
                Base64.NO_WRAP);
    }

    /**
     * 主机剪贴板里的**图片** → 手机相册目录。
     *
     * <p>为什么落在 Pictures/androdesk 而不是 Download 或 /data/local/tmp：
     * 用户真正想要的是“在 App 里选图时能直接找到它” —— 那就得进媒体库（相册/文档选择器能看到）。
     * Pictures 是标准的图片公共目录，shell(uid 2000) 往这里写不需要任何运行时权限；
     * 自己再开一层 androdesk 子目录，不会和用户自己的照片混在一起，也方便整目录清理。
     *
     * <p>写完后调 MediaScannerConnection 扫一下：不扫描的话文件在那里、但相册看不到（
     * 很多“丢图”的抱怨就是这个）。
     *
     * <p>★ 不能用 {@code Environment.getExternalStoragePublicDirectory()}：它会走
     * StorageManager.getVolumeList(uid, callingPackage)，而我们这个 app_process 的
     * “调用包名”与 uid(2000) 对不上，服务端直接抛
     * {@code SecurityException: callingPackage does not match UID}（实测就是这个原因导致
     * 一开始存图全失败）。改成固定的公共目录路径：shell(uid 2000) 对这目录本来就有写权限。
     *
     * @return 写成后的绝对路径；失败返回 null
     */
    static String saveImage(byte[] png) {
        if (png == null || png.length == 0) return null;
        // 依次尝试：外部存储标准路径 → /sdcard 别名 → /data/local/tmp 兵底（至少不丢数据）
        final String[] bases = {
                "/storage/emulated/0/Pictures/androdesk",
                "/sdcard/Pictures/androdesk",
                "/data/local/tmp/androdesk-images",
        };
        for (String base : bases) {
            try {
                java.io.File dir = new java.io.File(base);
                if (!dir.exists() && !dir.mkdirs()) {
                    Log.w(TAG, "saveImage: 建目录失败 " + base);
                    continue;
                }
                String name = "androdesk-" + new java.text.SimpleDateFormat("yyyyMMdd-HHmmss-SSS",
                        java.util.Locale.US).format(new java.util.Date()) + ".png";
                java.io.File f = new java.io.File(dir, name);
                try (java.io.FileOutputStream fo = new java.io.FileOutputStream(f)) {
                    fo.write(png);
                    fo.flush();
                }
                final String path = f.getAbsolutePath();
                Log.i(TAG, "saveImage: " + path + " bytes=" + png.length);
                scan(path);
                return path;
            } catch (Throwable t) {
                Log.w(TAG, "saveImage 失败 " + base, t);
            }
        }
        return null;
    }

    /** 让媒体库收下这个文件。
     *
     * <p>★ 不能在**本进程**里调 {@code MediaScannerConnection.scanFile}：它会在自己的回调
     * 线程里去 acquireProvider(MediaProvider)，而那一步同样撞上“callingPackage does not
     * match UID”（app_process 里包名/uid 对不上），异常又不在我们手里，直接变成
     * {@code E AndroidRuntime} 把整个受控端进程干掉（实测：存图成功后受控端被杀，所有窗口掉线）。
     *
     * <p>所以改成**另起一个 shell 子进程**去做：它挂的是真 com.android.shell，不会碰包名校验，
     * 就算失败也只是子进程返回非零，绝不影响受控端本身。
     */
    private static void scan(String path) {
        // ① 老式扫描广播（多数 ROM 仍会处理）
        run("am broadcast -a android.intent.action.MEDIA_SCANNER_SCAN_FILE -d file://" + path
                + " >/dev/null 2>&1");
        // ② 備选：直接往媒体库插一条记录（广播没用时还能进相册）
        run("content insert --uri content://media/external/images/media"
                + " --bind _data:s:" + path + " --bind mime_type:s:image/png >/dev/null 2>&1");
    }

    private static void run(String cmd) {
        try {
            Process p = Runtime.getRuntime().exec(new String[]{"/system/bin/sh", "-c", cmd});
            p.waitFor();
        } catch (Throwable t) {
            Log.w(TAG, "扫描子进程失败: " + cmd, t);
        }
    }

    static String unb64(String s) {
        try {
            return new String(Base64.decode(s, Base64.NO_WRAP),
                    java.nio.charset.StandardCharsets.UTF_8);
        } catch (Throwable t) {
            return null;
        }
    }
}
