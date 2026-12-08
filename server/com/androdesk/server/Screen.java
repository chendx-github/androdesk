package com.androdesk.server;

import android.hardware.display.DisplayManager;
import android.hardware.display.VirtualDisplay;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaFormat;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Log;
import android.view.Surface;

import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.nio.ByteBuffer;

/**
 * 一块虚拟屏 + 一个 H.264 编码器（对应 MacDesk 的 GuestUserService.GuestScreen）。
 *
 * 关键取舍（沿用源项目的实测结论）：
 *  · 必须用 VIRTUAL_DISPLAY_FLAG_TRUSTED(1<<10)：非 TRUSTED 的屏承载别人的 Activity 时，
 *    App 内部 startActivity(NEW_TASK) 会被系统搬回主屏（"子页面逃逸"）。
 *  · 释放 PUBLIC 屏时系统会把里面的 task 迁移到默认屏 → 这就是"App 突然跑到手机上"的根因，
 *    所以 CLOSE 只做挂起（不 release），只有 STOP 才 release。
 *  · 编码器输入 surface 一旦 stop 就失效，重新 setSurface 会导致 SurfaceFlinger 不再合成（黑窗），
 *    所以挂起时**不停编码器**，只把码率/帧率降到最低并把帧丢掉。
 */
final class Screen {
    private static final String TAG = "AdbServer";

    final int winId;
    // 分辨率/dpi 可改（RESIZE），所以不是 final
    volatile int w, h;
    volatile int dpi;
    final String pkg;
    final String activity;
    final int userId;

    VirtualDisplay vd;
    int displayId = -1;
    boolean uhidOk;              // 这块屏有没有真正的 HID 键盘（见 Uhid.java）
    boolean uhidMouseOk;         // 有没有真正的 HID 鼠标（MMODE 2 才建）
    String ownerSession = "";       // 这块屏属于哪个主机会话（帧只发给它）
    int ownerConn;               // 开/认领这块屏的主机控制连接序号（孤儿清理用）
    int keyMode = -1;            // -1 还没设过；0 = 真键盘(uhid)、1 = 注入（每个 App 单独可调）
    volatile int mouseMode = 1;  // 0 = 触摸、1 = 注入鼠标、2 = 真鼠标(uhid 相对模式)
    /**
     * 这块屏的状态栏高度（像素，已按本屏 dpi 换算）。主机用它把“系统装饰”那条从画面里裁掉：
     * 开了 SHOULD_SHOW_SYSTEM_DECORATIONS 之后，App 会按真实 inset 把顶部让出来，
     * 而窗口里那片区域对用户就是纯浪费（手机自己的状态栏还在手机上）。
     * 取法：读 framework 的 status_bar_height 资源，再按“本屏 dpi / 默认屏 dpi”缩放。
     */
    int statusBarPx;

    /**
     * 当前这次手势的 downTime（uptimeMillis 基准）。
     *
     * <p>为什么必须设备侧自己管：宿主发来的 downTime 是 0（它不知道设备的 uptime），
     * 而 Android 要求**整个手势的所有事件 downTime 一致**。以前每条命令各自
     * `downTime <= 0 ? now : downTime`，于是 DOWN/MOVE/UP 的 downTime 互不相同；
     * 手势识别器（ScaleGestureDetector / VelocityTracker / 长按）会算出手感异常的结果 ——
     * 实测表现就是"双指捏合发下去了，地图却不缩放"。
     */
    volatile long gestureDown;

    /** 取本次事件的 downTime：DOWN 开新手势并记住，其余沿用。 */
    long downTimeFor(int action) {
        final long now = android.os.SystemClock.uptimeMillis();
        if (action == 0) {                 // ACTION_DOWN
            gestureDown = now;
        } else if (gestureDown <= 0) {     // 没收到 DOWN 就来了 MOVE/UP（重连等）：兜底
            gestureDown = now;
        }
        return gestureDown;
    }

    private MediaCodec codec;
    private Surface inputSurface;
    private HandlerThread drainThread;
    private volatile boolean released;
    private volatile boolean suspended;
    private long frames;
    private long bytes;
    // 编码侧延迟统计（画面产生 → 编码器吐出），同一只钟相减，不受主机时钟影响
    private long ageSumUs, ageMaxUs;
    private int ageN;

    Screen(int winId, int w, int h, int dpi, String pkg, String activity, int userId) {
        this.winId = winId;
        this.w = w;
        this.h = h;
        this.dpi = dpi;
        this.pkg = pkg;
        this.activity = activity;
        this.userId = userId;
        this.statusBarPx = readStatusBarPx(dpi);
    }

    /** 读 framework 的 status_bar_height（AOSP 24dp / MIUI 更大），并按本屏 dpi 换算成像素。 */
    private static int readStatusBarPx(int dpi) {
        try {
            Class<?> r = Class.forName("com.android.internal.R$dimen");
            Object id = r.getField("status_bar_height").get(null);
            int resId = id instanceof Integer ? (Integer) id : Integer.parseInt(String.valueOf(id));
            int basePx = Main.ctx.getResources().getDimensionPixelSize(resId);
            int baseDpi = Main.ctx.getResources().getDisplayMetrics().densityDpi;
            if (baseDpi <= 0 || dpi <= 0) return basePx;
            return Math.round(basePx * (float) dpi / baseDpi);
        } catch (Throwable t) {
            Log.w(TAG, "读 status_bar_height 失败（裁切会退化为 0）", t);
            return 0;
        }
    }

    /**
     * 建编码器。`operating-rate` 是延迟优化的关键键，但它会让每个实例占用更"独占"的
     * 硬件资源：实测本机（qcom c2.qti.avc.encoder）同时只能有 2 个带 240 的实例，
     * 第 3 个 `codec.start()` 直接抛 CodecException（无消息）→ 窗口开不出来。
     * 所以这里做「降级重试」：带 operating-rate 起不来就退回不带，绝不让参数把窗口开死。
     */
    private void createCodec() throws Exception {
        final int encRate = sysPropInt("debug.androdesk.enc_rate", 120);
        try {
            createCodec(encRate);
        } catch (Throwable t) {
            if (encRate <= 0) throw t;
            Log.w(TAG, "编码器带 operating-rate=" + encRate + " 起不来（窗口多/资源紧），"
                    + "退回默认速率重试 win=" + winId, t);
            releaseCodec();
            createCodec(0);
        }
    }

    /** 丢掉半成品编码器（start 失败时资源可能还挂着，必须先放掉再重试）。 */
    private void releaseCodec() {
        try {
            if (codec != null) {
                codec.stop();
            }
        } catch (Throwable ignore) {
        }
        try {
            if (codec != null) {
                codec.release();
            }
        } catch (Throwable ignore) {
        }
        codec = null;
        try {
            if (inputSurface != null) inputSurface.release();
        } catch (Throwable ignore) {
        }
        inputSurface = null;
        if (drainThread != null) {
            drainThread.quitSafely();
            drainThread = null;
        }
    }

    private void createCodec(int encRate) throws Exception {
        // 低延迟编码器：Baseline（无 B 帧）+ 小 GOP + LOW_LATENCY + CBR。
        MediaFormat fmt = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, w & ~1,
                h & ~1);
        fmt.setInteger(MediaFormat.KEY_COLOR_FORMAT,
                MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface);
        fmt.setInteger(MediaFormat.KEY_BIT_RATE, bitrateFor(w, h));
        fmt.setInteger(MediaFormat.KEY_FRAME_RATE, 60);
        fmt.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1);
        fmt.setInteger(MediaFormat.KEY_BITRATE_MODE,
                MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_CBR);
        trySet(fmt, "profile", MediaCodecInfo.CodecProfileLevel.AVCProfileBaseline);
        trySet(fmt, "level", MediaCodecInfo.CodecProfileLevel.AVCLevel41);
        trySet(fmt, MediaFormat.KEY_MAX_B_FRAMES, 0);
        trySet(fmt, "latency", 1);                     // 部分厂商键；失败无害
        trySet(fmt, "low-latency", 1);
        try {
            fmt.setInteger(MediaFormat.KEY_LOW_LATENCY, 1); // API 30+ 的官方低延迟开关
        } catch (Throwable ignore) {
        }
        try {
            fmt.setInteger(MediaFormat.KEY_PRIORITY, 0);     // 0 = realtime
        } catch (Throwable ignore) {
        }
        // 告诉编码器"我期望的高帧率"：不设时部分厂商实现按 30fps 节流，
        // 表现就是 devAge 稳定在 2 帧（32ms）而不是 1 帧。可用 debug.macdesk.enc_rate 覆盖做 A/B。
        // 0 = 不设（厂商默认）。A/B：adb shell setprop debug.androdesk.enc_rate <0|60|120|240>
        // encRate: 0=不设（厂商默认，并发最宽松）；120=devAge 25~27ms；240=21~24ms 但只容 2 个实例
        if (encRate > 0) {
            trySet(fmt, "operating-rate", encRate);
            trySet(fmt, MediaFormat.KEY_OPERATING_RATE, encRate);
        }
        trySet(fmt, "max-fps-to-encoder", 0);

        codec = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_VIDEO_AVC);
        codec.configure(fmt, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
        inputSurface = codec.createInputSurface();
        {
            // 把真正生效的编码参数打出来：厂商实现会静默忽略不认识的键，
            // 不打日志就分不清"设了没生效"还是"生效了但没用"（本项目的踩坑惯例）。
            MediaFormat eff = codec.getInputFormat();
            Log.i(TAG, "encoder win=" + winId + " name=" + codec.getName()
                    + " " + (w & ~1) + "x" + (h & ~1)
                    + " latency=" + eff.getInteger("latency", -1)
                    + " operating-rate=" + eff.getInteger("operating-rate", -1)
                    + " req-rate=" + sysPropInt("debug.androdesk.enc_rate", 120)
                    + " bitrate-mode=" + eff.getInteger(MediaFormat.KEY_BITRATE_MODE, -1)
                    + " bframes=" + eff.getInteger("max-bframes", -1)
                    + " codec-latency=" + codecLatencyUs(codec));
        }

        // ★ setCallback 必须在 start() 之前（Running 态调用会抛
        //   "Invalid to call at Running state; only valid at Initialized state"，实测 2026-11-23）
        drainThread = new HandlerThread("drain-" + winId);
        drainThread.start();
        final Handler handler = new Handler(drainThread.getLooper());
        codec.setCallback(new MediaCodec.Callback() {
            @Override
            public void onInputBufferAvailable(MediaCodec mc, int index) {
                // surface 输入模式：不喂输入缓冲，直接忽略通知
            }

            @Override
            public void onOutputBufferAvailable(MediaCodec mc, int index, MediaCodec.BufferInfo info) {
                onOutput(mc, index, info);
            }

            @Override
            public void onError(MediaCodec mc, MediaCodec.CodecException e) {
                Log.e(TAG, "encoder error win=" + winId, e);
            }

            @Override
            public void onOutputFormatChanged(MediaCodec mc, MediaFormat format) {
                // CSD（SPS/PPS）：既作为初始化数据发给 PC，也会 in-band 出现在 IDR 前
                sendCsd(format.getByteBuffer("csd-0"), format.getByteBuffer("csd-1"));
            }
        }, handler);
        codec.start();
    }

    void start() throws Exception {
        createCodec();

        // 可信虚拟屏（源项目同款 flags）+ 旋转随内容（否则 App 请求横屏会被平台忽略）
        final int FLAG_TRUSTED = 1 << 10;
        final int FLAG_ROTATES_WITH_CONTENT = 1 << 7;
        // ★ 必须带 SUPPORTS_TOUCH：DisplayManagerService 只给 touch==TOUCH_VIRTUAL 的显示器
        //   生成 DisplayViewport；没有 viewport，InputReader 就会把绑到这块屏的 uhid 设备
        //   标成 Enabled:false（InputDevice.cpp 的"associated display but no viewport"分支），
        //   于是内核事件写了也不读 → 这就是"设备建起来了但按键不生效"的真根因。scrcpy 也设了这一位。
        final int FLAG_SUPPORTS_TOUCH = 1 << 6;
        // 输入焦点归这块屏自己（scrcpy 的 --new-display 同款）：
        // 没有 OWN_FOCUS 时，输入焦点留在默认屏，**uhid 真键盘的按键根本到不了这块屏**
        // （注入方式因为显式 setDisplayId 还能work，所以以前没暴露）。实测：加了之后
        // `dumpsys input` 里这块 display 才有 FocusedWindow。OWN_DISPLAY_GROUP 让它自成一组。
        final int FLAG_OWN_DISPLAY_GROUP = 1 << 11;
        final int FLAG_OWN_FOCUS = 1 << 14;
        // ★ 系统装饰（状态栏/导航栏）：1<<9。不给这一位，虚拟屏上**根本没有状态栏窗口**，
        //   而 MIUI 系 App（微信/淘宝/设置）是按系统资源里的 status_bar_height 自己给顶部
        //   预留一块的（不是读真实 WindowInsets），于是那块地方没人画 → 用户看到的
        //   “App 画面内顶部一大片空白”。scrcpy 的新显示屏默认也带这一位
        //   （它的开关叫 --no-vd-system-decorations）。
        //   A/B：adb shell setprop debug.androdesk.vd_decorations 1 打开
        final int FLAG_SHOULD_SHOW_SYSTEM_DECORATIONS = 1 << 9;
        // 默认**关**：本机（MIUI）一旦带上这一位，系统会在副屏上再建一套
        // MiuiTaskbarNavWindow + SecondaryDisplayLauncher（副屏桌面/任务栏），
        // 实测会把我们的 App 画面盖成纯黑 —— 装饰位在这里弊大于利。
        // 仍然保留能力（setprop debug.androdesk.vd_decorations 1 可开）。
        final boolean showDecorations = sysPropInt("debug.androdesk.vd_decorations", 0) != 0;
        final int extra = sysPropInt("debug.androdesk.vd_flags_extra", 1) == 0 ? 0
                : (android.os.Build.VERSION.SDK_INT >= 34
                           ? (FLAG_OWN_FOCUS | FLAG_OWN_DISPLAY_GROUP)
                           : (android.os.Build.VERSION.SDK_INT >= 33 ? FLAG_OWN_DISPLAY_GROUP : 0));
        DisplayManager dm = (DisplayManager) Main.ctx.getSystemService(android.content.Context.DISPLAY_SERVICE);
        final int flags = FLAG_TRUSTED | FLAG_ROTATES_WITH_CONTENT | FLAG_SUPPORTS_TOUCH | extra
                | (showDecorations ? FLAG_SHOULD_SHOW_SYSTEM_DECORATIONS : 0)
                | DisplayManager.VIRTUAL_DISPLAY_FLAG_OWN_CONTENT_ONLY
                | DisplayManager.VIRTUAL_DISPLAY_FLAG_PUBLIC;
        // 虚拟屏刷新率：默认 60Hz → SurfaceFlinger 合成要等最多 16.7ms，
        // 这段等待直接算进 devAge（画面产生 → 编码器吐出）。API 33+ 可以用
        // VirtualDisplayConfig#setRequestedRefreshRate 显式要求 120Hz，把这段等待减半。
        // 默认 0（= 平台默认 60Hz）：实测升到 120Hz 对延迟没有收益（devAge 21→23ms，
        // 反而多一倍合成开销），只保留能力，不默认开。
        // A/B：adb shell setprop debug.androdesk.vd_hz 120
        final int vdHz = sysPropInt("debug.androdesk.vd_hz", 0);
        if (sysPropInt("debug.androdesk.dumpdm", 0) == 1) {
            // 临时诊断：把运行时真正存在的 createVirtualDisplay 重载打出来
            for (java.lang.reflect.Method m : android.hardware.display.DisplayManager.class
                    .getDeclaredMethods()) {
                if (!m.getName().equals("createVirtualDisplay")) continue;
                StringBuilder sb = new StringBuilder("dm-method " + m.getReturnType().getSimpleName()
                        + " createVirtualDisplay(");
                Class<?>[] ps = m.getParameterTypes();
                for (int i = 0; i < ps.length; i++) {
                    if (i > 0) sb.append(", ");
                    sb.append(ps[i].getSimpleName());
                }
                Log.i(TAG, sb.append(")").toString());
            }
        }
        boolean created = false;
        if (vdHz > 0 && android.os.Build.VERSION.SDK_INT >= 33) {
            try {
                // 注意：SDK stub 里 runtime 只有 createVirtualDisplay(VirtualDisplayConfig)
                // 这一个 config 版本（带 Surface 的重载在本机不存在，实测 NoSuchMethodException），
                // 而 Builder 提供 setSurface —— 所以把 Surface 放进 config 里。
                android.hardware.display.VirtualDisplayConfig cfg =
                        new android.hardware.display.VirtualDisplayConfig.Builder(
                                "androdesk" + winId, w, h, dpi)
                                .setFlags(flags)
                                .setRequestedRefreshRate(vdHz)
                                .setSurface(inputSurface)
                                .build();
                vd = dm.createVirtualDisplay(cfg);
                created = vd != null;
                Log.i(TAG, "createDisplay(v2) id=" + winId + " hz=" + vdHz
                        + " display=" + (vd != null && vd.getDisplay() != null
                                             ? vd.getDisplay().getDisplayId()
                                             : -1));
            } catch (Throwable t) {
                Log.w(TAG, "VirtualDisplayConfig 建屏失败，退回旧接口 hz=" + vdHz, t);
            }
        }
        if (!created) {
            vd = dm.createVirtualDisplay("androdesk" + winId, w, h, dpi, inputSurface,
                    flags, null, null);
        }
        displayId = vd.getDisplay().getDisplayId();
        // 真键盘（含"绑到这块屏"）：成功的话系统把我们当外接键盘，
        // 输入法不再弹全屏软键盘、Shift 能切中英文。失败就继续用注入方式。
        uhidOk = Uhid.createKeyboard(displayId, displayUniqueId(), "androdesk kb" + winId);
        if (keyMode == 1) Uhid.setInjectOnly(displayId, true);
        if (mouseMode == 2) ensureUhidMouse();
        applyImePolicy();
        startRotationWatch();
        Log.i(TAG, "createDisplay id=" + winId + " display=" + displayId
                + " " + w + "x" + h + "@" + dpi + " flags=0x" + Integer.toHexString(flags)
                + " decorations=" + (showDecorations ? 1 : 0)
                + " pkg=" + pkg);

    }

    // 旋转：VD 带 ROTATES_WITH_CONTENT，应用请求横屏时平台会把**显示内容**转 90°，
    // 但编码器输出面尺寸不变（收到的是"竖着的一张图里塞了转过的内容"）。所以要把
    // display.getRotation() 告诉主机，让它在绘制时旋转纹理并交换窗口长宽。
    private int lastRot = -1;

    private void startRotationWatch() {
        if (drainThread == null) return;
        final Handler hd = new Handler(drainThread.getLooper());   // 名字别用 h：会遮蔽字段 h(高度)
        hd.post(new Runnable() {
            @Override
            public void run() {
                try {
                    if (released || vd == null) return;
                    android.view.Display d = vd.getDisplay();
                    if (d != null) {
                        int rot = d.getRotation();          // 0..3
                        if (rot != lastRot) {
                            lastRot = rot;
                            Log.i(TAG, "rotation win=" + winId + " -> " + rot);
                            Main.VidSink sink = Main.sinkFor(ownerSession);
                            if (sink != null) sink.sendRot(winId, rot);
                            // 注意：这里**不**自动对调 VD 宽高。实测那样做是错的 ——
                            // 分辨率换成横的、旋转又是 90°，应用按"再转回来"的竖屏布局，
                            // 结果是"竖屏内容被转进横屏缓冲"，画面歪着还被压扁。
                            // 真正的横竖屏由宿主的「方向」开关直接换分辨率（rotation 保持 0）。
                        }
                    }
                } catch (Throwable t) {
                    Log.w(TAG, "rotation 轮询失败 win=" + winId, t);
                }
                if (!released) hd.postDelayed(this, 400);
            }
        });
    }

    /** 键盘输入模式：0 = 真键盘（uhid，系统当成外接键盘）、1 = 注入（SOURCE_KEYBOARD）。 */
    void setKeyMode(int mode) {
        keyMode = mode == 1 ? 1 : 0;
        Uhid.setInjectOnly(displayId, keyMode == 1);
        if (keyMode == 0) ensureUhid();
    }

    /** 鼠标模式：0 = 触摸、1 = 注入鼠标（scrcpy 的 sdk）、2 = 真鼠标（uhid 相对模式）。 */
    void setMouseMode(int mode) {
        mouseMode = mode == 2 ? 2 : (mode == 0 ? 0 : 1);
        if (mouseMode == 2) ensureUhidMouse();
        Log.i(TAG, "输入模式 display=" + displayId + " 鼠标="
                + (mouseMode == 0 ? "触摸" : mouseMode == 1 ? "注入鼠标" : "真鼠标(uhid)")
                + " uhid=" + (uhidMouseOk ? 1 : 0));
    }

    /** 供 OPEN 复用屏时调用：服务重启后 uhid 键盘没了，这里补建一个。 */
    void ensureUhid() {
        if (!uhidOk && displayId > 0) {
            uhidOk = Uhid.createKeyboard(displayId, displayUniqueId(), "androdesk kb" + winId);
            if (keyMode == 1) Uhid.setInjectOnly(displayId, true);
        }
        if (mouseMode == 2) ensureUhidMouse();
    }

    private void ensureUhidMouse() {
        if (uhidMouseOk || displayId <= 0) return;
        uhidMouseOk = Uhid.createMouse(displayId, displayUniqueId(), "androdesk mouse" + winId);
    }

    /** 给 `UHIDDIAG` 用：kb/mouse/port/assoc/writes/errs/node 一行 key=value。 */
    String uhidDiag() {
        return Uhid.diag(displayId);
    }

    /** Display#getUniqueId() 是隐藏 API，反射取；拿不到就返回 null（uhid 会因此不启用）。 */
    private String displayUniqueId() {
        try {
            Object d = vd.getDisplay();
            return (String) d.getClass().getMethod("getUniqueId").invoke(d);
        } catch (Throwable t) {
            Log.w(TAG, "getUniqueId 失败 display=" + displayId
                    + " : " + t.getClass().getSimpleName());
            return null;
        }
    }

    /**
     * 把软键盘（输入法）画到**这块虚拟屏**上 —— 不设的话键盘永远调不出来。
     *
     * 原因：Android 对"非默认屏"的 IME 策略默认是 FALLBACK_DISPLAY(1)，也就是把输入法窗口
     * 放到**默认屏（手机自己的屏幕）**上。我们只抓这块虚拟屏的内容，所以键盘在手机屏上弹，
     * 我们的窗口里什么都看不到，表现就是"调不出输入法"。
     *
     * scrcpy 的 --new-display 也是同一个坑，它给的是 --display-ime-policy=local，
     * 内部就是 `IWindowManager.setDisplayImePolicy(displayId, DISPLAY_IME_POLICY_LOCAL=0)`。
     * （纯镜像模式没有这个问题：它抓的就是默认屏，键盘本来就在那块屏上。）
     */
    private void applyImePolicy() {
        setImePolicy(sysPropInt("debug.androdesk.ime_policy", 0));
    }

    /** 0 = LOCAL（键盘/候选条画在这块屏，默认）、1 = FALLBACK_DISPLAY、2 = HIDE。 */
    boolean setImePolicy(int policy) {
        try {
            final int LOCAL = policy;
            Class<?> sm = Class.forName("android.os.ServiceManager");
            Object binder = sm.getMethod("getService", String.class).invoke(null, "window");
            Class<?> stub = Class.forName("android.view.IWindowManager$Stub");
            Object wm = stub.getDeclaredMethod("asInterface", android.os.IBinder.class)
                                .invoke(null, binder);
            java.lang.reflect.Method get = wm.getClass().getMethod("getDisplayImePolicy", int.class);
            java.lang.reflect.Method set =
                    wm.getClass().getMethod("setDisplayImePolicy", int.class, int.class);
            int before = (int) get.invoke(wm, displayId);
            if (before != LOCAL) set.invoke(wm, displayId, LOCAL);
            int after = (int) get.invoke(wm, displayId);
            Log.i(TAG, "imePolicy win=" + winId + " display=" + displayId
                    + " " + before + " -> " + after + "（0=local 1=fallback 2=hide）");
            return after == LOCAL;
        } catch (Throwable t) {
            Throwable c = (t instanceof java.lang.reflect.InvocationTargetException
                           && t.getCause() != null) ? t.getCause() : t;
            Log.w(TAG, "imePolicy 设置失败 win=" + winId + " display=" + displayId
                    + " : " + c.getClass().getSimpleName() + " " + c.getMessage());
            return false;
        }
    }

    /** 排查用：这块屏的 IME 策略 + 输入法是否已连接/已显示（配合 dumpsys input_method）。 */
    String imeDiag() {
        int policy = -1;
        try {
            Class<?> sm = Class.forName("android.os.ServiceManager");
            Object binder = sm.getMethod("getService", String.class).invoke(null, "window");
            Class<?> stub = Class.forName("android.view.IWindowManager$Stub");
            Object wm = stub.getDeclaredMethod("asInterface", android.os.IBinder.class)
                                .invoke(null, binder);
            policy = (int) wm.getClass().getMethod("getDisplayImePolicy", int.class)
                             .invoke(wm, displayId);
        } catch (Throwable ignore) {
        }
        String shown = "?";
        try {
            Process pr = Runtime.getRuntime().exec(
                    new String[]{"/system/bin/sh", "-c", "dumpsys input_method | grep -m1 mInputShown"});
            java.io.BufferedReader r =
                    new java.io.BufferedReader(new java.io.InputStreamReader(pr.getInputStream()));
            String line = r.readLine();
            if (line != null) shown = line.trim();
        } catch (Throwable ignore) {
        }
        return "win=" + winId + " display=" + displayId + " uhid=" + (uhidOk ? 1 : 0)
               + " policy=" + policy
               + "（0=local 1=fallback 2=hide） " + shown;
    }

    /** 硬键盘存在时是否也弹软键盘（Settings.Secure，全局生效；只在被显式调用时改）。 */
    static void setShowImeWithHardKeyboard(boolean on) {
        try {
            // 系统设置项，shell 有权限；比自己去构造 ContentResolver 可靠
            Runtime.getRuntime().exec(new String[]{"/system/bin/sh", "-c",
                    "settings put secure show_ime_with_hard_keyboard " + (on ? "1" : "0")});
            Log.i(TAG, "show_ime_with_hard_keyboard=" + (on ? 1 : 0));
        } catch (Throwable t) {
            Log.w(TAG, "写 show_ime_with_hard_keyboard 失败", t);
        }
    }

    /** 读系统属性（shell 进程可以 setprop debug.*，便于不重编就做 A/B）。 */
    private static int sysPropInt(String key, int def) {
        try {
            Class<?> sp = Class.forName("android.os.SystemProperties");
            java.lang.reflect.Method get = sp.getDeclaredMethod("get", String.class, String.class);
            Object v = get.invoke(null, key, String.valueOf(def));
            return Integer.parseInt(String.valueOf(v));
        } catch (Throwable t) {
            return def;
        }
    }

    /** CodecCapabilities#getLatency()：厂商自己报的编码器延迟（µs），-1 = 不支持该查询。 */
    private int codecLatencyUs(MediaCodec mc) {
        try {
            android.media.MediaCodecInfo info = mc.getCodecInfo();
            android.media.MediaCodecInfo.CodecCapabilities cap =
                    info.getCapabilitiesForType(MediaFormat.MIMETYPE_VIDEO_AVC);
            // getLatency() 在 SDK stub 里不一定有（各版本 stub 不一致）→ 反射，失败就当不支持
            java.lang.reflect.Method m =
                    android.media.MediaCodecInfo.CodecCapabilities.class.getMethod("getLatency");
            Object v = m.invoke(cap);
            return v instanceof Integer ? (Integer) v : -1;
        } catch (Throwable ignore) {
        }
        return -1;
    }

    private static void trySet(MediaFormat f, String key, int value) {
        try {
            f.setInteger(key, value);
        } catch (Throwable ignore) {
        }
    }

    private static int bitrateFor(int w, int h) {
        // 目标 0.12 bit/px/frame 量级：1080x1440@60 ≈ 12Mbps；有线 USB 完全吃得住
        long px = (long) w * h;
        int bps = (int) Math.max(2_000_000L, Math.min(24_000_000L, px * 60L / 8L));
        return bps;
    }

    /** 最近一次的 SPS+PPS：重连/复用屏时必须重发，否则新客户端没有 extradata，只能解出错帧。 */
    private byte[] csdCached;

    /**
     * 重连后补发 CSD 并立刻要一个 IDR。
     *
     * 为什么必须补发：CSD 只在 `onOutputFormatChanged` 里发过一次，那时连的是**上一个**
     * vid 连接；PC 端断线重连后新连接收不到 CSD → 解 P 帧全是
     * `non-existing PPS 0 referenced`（实测重连后连刷 200 行），画面要等 1s 的
     * IDR 间隔才有。所以复用屏时补发 CSD + 主动请求同步帧（keyframe）。
     */
    void resendCsdAndKeyframe() {
        Main.VidSink sink = Main.sinkFor(ownerSession);
        if (csdCached != null && csdCached.length > 0 && sink != null) {
            Log.i(TAG, "重发 csd win=" + winId + " len=" + csdCached.length);
            sink.send(winId, 2 /*CSD*/, 0, csdCached, csdCached.length);
        }
        try {
            android.os.Bundle p = new android.os.Bundle();
            p.putInt(android.media.MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0);
            if (codec != null) codec.setParameters(p);
            Log.i(TAG, "请求同步帧 win=" + winId);
        } catch (Throwable t) {
            Log.w(TAG, "请求同步帧失败 win=" + winId, t);
        }
    }

    private void sendCsd(ByteBuffer csd0, ByteBuffer csd1) {
        Main.VidSink sink = Main.sinkFor(ownerSession);
        if (sink == null) return;
        byte[] a = csd0 == null ? new byte[0] : toBytes(csd0);
        byte[] b = csd1 == null ? new byte[0] : toBytes(csd1);
        byte[] all = new byte[a.length + b.length];
        System.arraycopy(a, 0, all, 0, a.length);
        System.arraycopy(b, 0, all, a.length, b.length);
        Log.i(TAG, "csd win=" + winId + " len=" + all.length);
        csdCached = all;
        sink.send(winId, 2 /*CSD*/, 0, all, all.length);
    }

    private static byte[] toBytes(ByteBuffer buf) {
        buf.rewind();
        byte[] out = new byte[buf.remaining()];
        buf.get(out);
        return out;
    }

    private void onOutput(MediaCodec mc, int index, MediaCodec.BufferInfo info) {
        try {
            ByteBuffer buf = mc.getOutputBuffer(index);
            if (buf == null) return;
            if (info.size > 0) {
                buf.position(info.offset);
                buf.limit(info.offset + info.size);
                byte[] data = new byte[info.size];
                buf.get(data);
                frames++;
                bytes += info.size;
                if (suspended) return;                 // 挂起：编码照跑，帧丢弃（保住 input surface）
                Main.VidSink sink = Main.sinkFor(ownerSession);
                if (sink == null) return;
                final boolean key = (info.flags & MediaCodec.BUFFER_FLAG_KEY_FRAME) != 0;
                // 帧头里的 pts 统一改用「发送时刻的 System.nanoTime()/1000」：
                //   主机只需要「设备发出 → 主机收到」这一段（传输），
                //   而 MediaCodec 给的 presentationTimeUs 时基不确定，算出来的 delay 会离谱。
                // 编码侧延迟（画面产生 → 编码器吐出）在设备本地用同一只钟算，日志里给 devAge。
                final long nowUs = System.nanoTime() / 1000;
                if (info.presentationTimeUs > 0 && info.presentationTimeUs <= nowUs) {
                    final long ageUs = nowUs - info.presentationTimeUs;   // 同机同钟，无时钟差
                    ageSumUs += ageUs;
                    ageMaxUs = Math.max(ageMaxUs, ageUs);
                    ageN++;
                }
                sink.send(winId, key ? 1 : 0, nowUs, data, data.length);
                if (frames % 120 == 0) {
                    Log.i(TAG, "win=" + winId + " frames=" + frames
                            + " kbps≈" + (bytes * 8 / 1024)
                            + " devAge_p50≈" + (ageN > 0 ? (ageSumUs / ageN / 1000) : -1) + "ms"
                            + " devAge_max≈" + (ageMaxUs / 1000) + "ms");
                    ageSumUs = 0;
                    ageMaxUs = 0;
                    ageN = 0;
                }
            }
        } catch (Throwable t) {
            Log.w(TAG, "drain 异常 win=" + winId, t);
        } finally {
            try {
                mc.releaseOutputBuffer(index, false);
            } catch (Throwable ignore) {
            }
        }
    }

    /** 是否是"关窗挂起"状态（孤儿清理要放过它们：挂起的屏是刻意留着重用的）。 */
    boolean isSuspended() {
        return suspended;
    }

    void setSuspended(boolean on) {
        suspended = on;
        Log.i(TAG, "suspend win=" + winId + " on=" + on);
        try {
            android.os.Bundle p = new android.os.Bundle();
            p.putInt(MediaFormat.KEY_FRAME_RATE, on ? 5 : 60);
            codec.setParameters(p);
        } catch (Throwable ignore) {
        }
    }

    /** 画质：码率(kbps) + 目标帧率。编码器支持运行时改这两项，不用重建。 */
    void setParams(int kbps, int fps) {
        try {
            android.os.Bundle p = new android.os.Bundle();
            if (kbps > 0) p.putInt(MediaFormat.KEY_BIT_RATE, kbps * 1000);
            if (fps > 0) p.putInt(MediaFormat.KEY_FRAME_RATE, fps);
            codec.setParameters(p);
            Log.i(TAG, "params win=" + winId + " kbps=" + kbps + " fps=" + fps);
        } catch (Throwable t) {
            Log.w(TAG, "params 修改失败 win=" + winId, t);
        }
    }

    void setDpi(int newDpi) {
        try {
            vd.resize(w, h, Math.max(72, Math.min(640, newDpi)));
            Log.i(TAG, "dpi win=" + winId + " -> " + newDpi);
        } catch (Throwable t) {
            Log.w(TAG, "dpi 修改失败", t);
        }
    }

    /**
     * 改分辨率：**不释放虚拟屏**（PUBLIC 屏释放会把 task 迁到主屏 = App 逃出窗口），
     * 只做 vd.resize + 换一块新尺寸的编码器 Surface。
     * 顺序很重要：先建新编码器（新尺寸，CSD 会自动重发），再 resize VD，最后 setSurface；
     * 旧编码器放在最后停，避免中间有一段时间 VD 没有有效输出面。
     */
    synchronized void resize(int nw, int nh, int ndpi) {
        // H.264 编码器要求宽高是偶数：奇数尺寸会让 createCodec/start 出问题，
        // 表现是"resize 完成"但主机再也收不到 CSD/帧（实测 537x958 → 画面彻底冻住）。
        nw &= ~1;
        nh &= ~1;
        if (nw < 64 || nh < 64) {
            Log.w(TAG, "resize 尺寸太小，忽略 " + nw + "x" + nh);
            return;
        }
        if (nw == w && nh == h && ndpi == dpi) return;
        Log.i(TAG, "resize win=" + winId + " " + w + "x" + h + "@" + dpi
                + " -> " + nw + "x" + nh + "@" + ndpi);
        final MediaCodec oldCodec = codec;
        final Surface oldSurface = inputSurface;
        codec = null;
        inputSurface = null;
        try {
            // ① 必须先停旧编码器：多数设备不允许同时存在两个同尺寸编码器实例，
            //    先建新的会直接 `codec.start()` 抛 CodecException（实测 1080x1920 → 1080x1440）。
            try {
                if (oldCodec != null) oldCodec.stop();
            } catch (Throwable ignore) {
            }
            w = nw;
            h = nh;
            dpi = ndpi;
            try {
                createCodec();
            } catch (Throwable t) {
                // ② 有的尺寸/设备光 stop 还不够，必须彻底释放旧实例再建
                Log.w(TAG, "resize：stop 后建新编码器失败，改为彻底释放旧实例再试", t);
                try {
                    if (oldCodec != null) oldCodec.release();
                } catch (Throwable ignore) {
                }
                try {
                    if (oldSurface != null) oldSurface.release();
                } catch (Throwable ignore) {
                }
                createCodec();
            }
            // ③ 虚拟屏改尺寸 → 输出接到新编码器的 surface（surface→surface，绝不是 setSurface(null)）
            vd.resize(nw, nh, dpi);
            vd.setSurface(inputSurface);
            Log.i(TAG, "resize 完成 win=" + winId + " " + nw + "x" + nh + "@" + ndpi);
        } catch (Throwable t) {
            Log.e(TAG, "resize 失败 win=" + winId, t);
        } finally {
            try {
                if (oldCodec != null && oldCodec != codec) oldCodec.release();
            } catch (Throwable ignore) {
            }
            try {
                if (oldSurface != null && oldSurface != inputSurface) oldSurface.release();
            } catch (Throwable ignore) {
            }
        }
    }

    /** 只把 App 拉到前台（虚拟屏不重建）。用于断连重连后的 OPEN 复用。 */
    void launch() {
        String comp = pkg + "/" + activity;
        String cmd = "am start -W --display " + displayId + " --user " + userId + " -n " + comp;
        sh(cmd);
    }

    /**
     * 真·重启 App（设置面板的「重启 App」）。
     *
     * 只发 `am start` 是不够的：App 已经在前台时系统只会回
     * `Activity not started, intent has been delivered to currently running top-most instance`
     * —— 什么都没发生，用户看到的就是"重启无效"。必须先 force-stop 把进程杀掉（task 随之从
     * 虚拟屏消失），再重新 am start 到同一块屏。虚拟屏本身不释放，所以不会有 task 迁主屏的问题。
     */
    void restart() {
        String comp = pkg + "/" + activity;
        sh("am force-stop --user " + userId + " " + pkg);
        // 进程被杀到新进程起界面之间有一小段空窗，稍等一下再拉起来更稳
        try {
            Thread.sleep(150L);
        } catch (InterruptedException ignore) {
        }
        sh("am start -W --display " + displayId + " --user " + userId + " -n " + comp);
        // ★ 重启完必须补 CSD + 要一个 IDR：
        //   主机侧 relaunch() 会把 CSD 作废并置 waitingKey（等 IDR 才解），而 force-stop
        //   并不会重建编码器，所以**不会**有新的 onOutputFormatChanged → 主机永远等不到 CSD/IDR，
        //   表现就是"点重启 App 之后窗口一直黑着"（实测：relaunch 之后再无任何帧日志）。
        resendCsdAndKeyframe();
        Log.i(TAG, "restart App win=" + winId + " pkg=" + pkg + " (force-stop + am start + 同步帧)");
    }

    /** 执行并返回 stdout（USERS 这类要读结果的地方用）。 */
    static String sh1(String cmd) {
        StringBuilder sb = new StringBuilder();
        try {
            Process p = Runtime.getRuntime().exec(new String[]{"/system/bin/sh", "-c", cmd});
            java.io.BufferedReader r = new java.io.BufferedReader(
                    new java.io.InputStreamReader(p.getInputStream()));
            String line;
            while ((line = r.readLine()) != null) sb.append(line).append('\n');
            p.waitFor();
        } catch (Throwable ignore) {
        }
        return sb.toString();
    }

    /**
     * 物理面板灭/亮（scrcpy 的 setScreenPowerMode 同款）。
     *
     * 为什么不用 `input keyevent 223/26`：那两个走 PowerManager，会把设备送进 Sleep/Doze，
     * 虚拟屏的合成也跟着停；而 SurfaceControl.setDisplayPowerMode 只改“面板电源”，
     * DisplayManager 那边仍然是 ON，所以每块虚拟屏里的 App 照旧渲染、照旧出帧。
     * scrcpy 的 Alt+O / Alt+Shift+O 就是这个语义。
     *
     * @return null = 成功；否则是错误文本（回给主机打日志用）
     */
    private static volatile int lastPowerMode = -1;
    // 解析出来的物理屏 token 缓存起来：首次走 DisplayControl 会拉 systemserver classpath + 加载
    // android_servers，偶发 InvocationTargetException（实测小米 A17 第一次会抛），缓存后不再重踩。
    private static volatile android.os.IBinder cachedToken;

    static String setDisplayPower(boolean on) {
        final int mode = on ? 2 : 0;          // POWER_MODE_NORMAL=2 / POWER_MODE_OFF=0
        String err = setDisplayPowerOnce(on, mode, false);
        if (err != null) {
            // 首次调用可能因 DisplayControl 初始化失败而报错，重试一次（已经初始化过就很快）
            try {
                Thread.sleep(150);
            } catch (InterruptedException ignore) {
            }
            cachedToken = null;
            err = setDisplayPowerOnce(on, mode, true);
        }
        if (err == null) {
            lastPowerMode = mode;
            Log.i(TAG, "POWER " + (on ? "on" : "off") + " 完成");
        }
        return err;
    }

    /** 上一次本服务设置的屏态：-1 未知 / 0 off / 2 on（给主机回读用）。 */
    static String powerState() {
        return lastPowerMode < 0 ? "unknown" : (lastPowerMode == 0 ? "off" : "on");
    }

    private static String setDisplayPowerOnce(boolean on, int mode, boolean retry) {
        StringBuilder tried = new StringBuilder();
        try {
            Class<?> sc = Class.forName("android.view.SurfaceControl");
            java.lang.reflect.Method set =
                    sc.getMethod("setDisplayPowerMode", android.os.IBinder.class, int.class);
            if (cachedToken != null) {
                set.invoke(null, cachedToken, mode);
                return null;
            }
            // 取“内置/物理屏” token：不同 Android 版本名字和位置都变过，按老到新依次试。
            // 小米 HyperOS(Android 17) 上 getInternalDisplayToken 已经没了，只能走 DisplayControl。
            java.util.List<android.os.IBinder> tokens = new java.util.ArrayList<>();
            // ① Android 9-：getBuiltInDisplay(int)
            try {
                java.lang.reflect.Method m = sc.getMethod("getBuiltInDisplay", int.class);
                android.os.IBinder b = (android.os.IBinder) m.invoke(null, 0);
                if (b != null) tokens.add(b);
                tried.append(" builtIn=" + (b != null));
            } catch (Throwable t) {
                tried.append(" builtIn=无");
            }
            // ② Android 10~13：getInternalDisplayToken()
            if (tokens.isEmpty()) {
                try {
                    java.lang.reflect.Method m = sc.getMethod("getInternalDisplayToken");
                    android.os.IBinder b = (android.os.IBinder) m.invoke(null);
                    if (b != null) tokens.add(b);
                    tried.append(" internal=" + (b != null));
                } catch (Throwable t) {
                    tried.append(" internal=无");
                }
            }
            // ③ Android 14+：SurfaceControl 里还能用的物理屏 id → token
            if (tokens.isEmpty()) {
                try {
                    long[] ids = (long[]) sc.getMethod("getPhysicalDisplayIds").invoke(null);
                    java.lang.reflect.Method tok = sc.getMethod("getPhysicalDisplayToken", long.class);
                    for (long id : ids) {
                        android.os.IBinder b = (android.os.IBinder) tok.invoke(null, id);
                        if (b != null) tokens.add(b);
                    }
                    tried.append(" scIds=" + (ids == null ? -1 : ids.length));
                } catch (Throwable t) {
                    tried.append(" scIds=无");
                }
            }
            // ④ Android 14+ 的最终手段：这些内部方法搬到了 system_server 的 DisplayControl
            //    （scrcpy 同款：ClassLoaderFactory 拉 systemserver classpath + 加载 android_servers）
            if (tokens.isEmpty()) {
                try {
                    Class<?> dc = displayControlClass();
                    long[] ids = (long[]) dc.getMethod("getPhysicalDisplayIds").invoke(null);
                    java.lang.reflect.Method tok = dc.getMethod("getPhysicalDisplayToken", long.class);
                    for (long id : ids) {
                        android.os.IBinder b = (android.os.IBinder) tok.invoke(null, id);
                        if (b != null) tokens.add(b);
                    }
                    tried.append(" dcIds=" + (ids == null ? -1 : ids.length));
                } catch (Throwable t) {
                    // 把真正的 cause 带出去：InvocationTargetException.toString 只说“调用失败”
                    Throwable c = (t instanceof java.lang.reflect.InvocationTargetException
                                   && t.getCause() != null) ? t.getCause() : t;
                    tried.append(" dcIds=" + c.getClass().getSimpleName() + ":" + c.getMessage());
                }
            }
            if (tokens.isEmpty()) return "拿不到物理屏 token" + (retry ? "(重试)" : "") + tried;

            for (android.os.IBinder b : tokens) set.invoke(null, b, mode);   // 多物理屏就全改
            cachedToken = tokens.get(0);
            Log.i(TAG, "POWER " + (on ? "on" : "off") + " 屏数=" + tokens.size() + tried);
            return null;
        } catch (Throwable t) {
            Log.w(TAG, "POWER 失败", t);
            return t.getClass().getSimpleName() + ": " + t.getMessage()
                   + (retry ? "(重试)" : "") + tried;
        }
    }

    /** Android 14+：com.android.server.display.DisplayControl 要从 system_server 的 classpath 里拿。
     *
     * 必须**全局只建一次**：同一个 native 库（android_servers）只能绑定到一个 ClassLoader，
     * 第二次再 createClassLoader 加载同一个 DisplayControl 类，它的 native 方法没注册，
     * 调用就抛 InvocationTargetException（实测小米 A17：第一次成、后面全失败）。
     */
    private static Class<?> dcClass;

    private static Class<?> displayControlClass() throws Throwable {
        if (dcClass != null) return dcClass;
        java.lang.reflect.Method factory = Class.forName("com.android.internal.os.ClassLoaderFactory")
                .getDeclaredMethod("createClassLoader", String.class, String.class, String.class,
                                   ClassLoader.class, int.class, boolean.class, String.class);
        ClassLoader cl = (ClassLoader) factory.invoke(null, System.getenv("SYSTEMSERVERCLASSPATH"),
                                                     null, null,
                                                     ClassLoader.getSystemClassLoader(), 0, true, null);
        Class<?> dc = cl.loadClass("com.android.server.display.DisplayControl");
        java.lang.reflect.Method load =
                Runtime.class.getDeclaredMethod("loadLibrary0", Class.class, String.class);
        load.setAccessible(true);
        load.invoke(Runtime.getRuntime(), dc, "android_servers");
        dcClass = dc;
        return dc;
    }

    /**
     * 设方向（从 MacDesk 的 {@code VirtualAppDisplay.rotate()} 原样抄过来）。
     *
     * <p>三档语义：{@code -1}=自动（跟随 App）、{@code 0}=竖屏、{@code 1}=横屏。
     * <ul>
     *   <li>自动：{@code fixed-to-user-rotation default} + {@code user-rotation free}。
     *       两条都要发 —— 只解 free 不清 default，平台会把方向钉在用户上一次锁住的值上。</li>
     *   <li>竖/横：{@code fixed-to-user-rotation enabled} + {@code user-rotation lock 0|1}。</li>
     * </ul>
     * 之后平台自己会转这块屏的内容，主机会通过 'R' 包收到 rotation，去旋纹理 + 交换窗口长宽。
     * **不再靠“交换 VD 宽高”来表达方向**（那是旧做法，与平台旋转叠加就会歪/压扁）。
     */
    void setRotationMode(int mode) {
        final int id = displayId;
        if (id < 0) {
            Log.w(TAG, "设方向：屏未就绪 win=" + winId + " mode=" + mode);
            return;
        }
        if (mode < 0) {
            sh("cmd window fixed-to-user-rotation -d " + id + " default");
            sh("cmd window user-rotation -d " + id + " free");
        } else {
            sh("cmd window fixed-to-user-rotation -d " + id + " enabled");
            sh("cmd window user-rotation -d " + id + " lock " + mode);
        }
        Log.i(TAG, "设方向 display=" + id + " win=" + winId + " mode=" + mode);
    }

    static void sh(String cmd) {
        try {
            Process p = Runtime.getRuntime().exec(new String[]{"/system/bin/sh", "-c", cmd});
            StringBuilder sb = new StringBuilder();
            try (BufferedReader r = new BufferedReader(new InputStreamReader(p.getInputStream()))) {
                String line;
                while ((line = r.readLine()) != null) sb.append(line).append(' ');
            }
            int rc = p.waitFor();
            Log.i(TAG, "sh(" + rc + ") " + cmd + " -> " + sb.toString().trim());
        } catch (Throwable t) {
            Log.w(TAG, "sh 失败: " + cmd, t);
        }
    }

    /**
     * 结束这块屏上的**所有** App，而不只是启动时那个包。
     *
     * 为什么必须这样：realme 的设置一点进子页就换成 com.oplus.wirelesssettings 的
     * Activity（进程都不同），只 force-stop 启动包的话，PC 退出后那块屏上的界面还在，
     * 屏一释放就被系统迁到主屏 —— 表现就是"手机上凭空多出一个窗口"（实测 2026-11-23）。
     */
    void stopAppsOnDisplay() {
        java.util.Set<String> pkgs = new java.util.LinkedHashSet<>();
        pkgs.add(pkg);
        pkgs.addAll(packagesOnDisplay(displayId));
        for (String p : pkgs) {
            if (p == null || p.isEmpty() || "android".equals(p)) continue;
            sh("am force-stop --user " + userId + " " + p);
        }
        Log.i(TAG, "stopAppsOnDisplay display=" + displayId + " pkgs=" + pkgs);
    }

    /** 从 dumpsys activity activities 里抠出某块 display 上出现过的包名。 */
    static java.util.List<String> packagesOnDisplay(int did) {
        java.util.List<String> out = new java.util.ArrayList<>();
        if (did < 0) return out;
        try {
            Process p = Runtime.getRuntime().exec(new String[]{"/system/bin/sh", "-c",
                    "dumpsys activity activities"});
            java.io.BufferedReader r = new java.io.BufferedReader(
                    new InputStreamReader(p.getInputStream()));
            String line;
            boolean in = false;
            java.util.regex.Pattern disp = java.util.regex.Pattern.compile("^Display #(\\d+)");
            java.util.regex.Pattern pk = java.util.regex.Pattern.compile("u\\d+ ([A-Za-z0-9._]+)/");
            while ((line = r.readLine()) != null) {
                String t = line.trim();
                java.util.regex.Matcher md = disp.matcher(t);
                if (md.find()) {
                    in = Integer.parseInt(md.group(1)) == did;
                    continue;
                }
                if (!in) continue;
                java.util.regex.Matcher mp = pk.matcher(t);
                while (mp.find()) out.add(mp.group(1));
            }
            p.waitFor();
        } catch (Throwable ignore) {
        }
        return out;
    }

    /** 是不是同一块屏（规格 + 目标 App 全一致）——重连时用它决定"复用"还是"重建"。 */
    boolean matches(int w, int h, int dpi, String pkg, String act, int user) {
        return this.w == w && this.h == h && this.dpi == dpi
                && eq(this.pkg, pkg) && eq(this.activity, act) && this.userId == user;
    }

    private static boolean eq(String a, String b) {
        return a == null ? b == null : a.equals(b);
    }

    void release() {
        released = true;
        if ((uhidOk || uhidMouseOk) && displayId > 0) {
            Uhid.release(displayId);        // 键盘+鼠标共用一套，一起关（最后一个设备关掉才解除绑屏）
            uhidOk = false;
            uhidMouseOk = false;
        }
        try {
            if (vd != null) vd.release();
        } catch (Throwable ignore) {
        }
        vd = null;
        try {
            if (codec != null) {
                codec.stop();
                codec.release();
            }
        } catch (Throwable ignore) {
        }
        codec = null;
        try {
            if (inputSurface != null) inputSurface.release();
        } catch (Throwable ignore) {
        }
        if (drainThread != null) drainThread.quitSafely();
        Log.i(TAG, "releaseDisplay win=" + winId);
    }
}