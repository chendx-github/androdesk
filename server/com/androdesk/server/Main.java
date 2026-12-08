package com.androdesk.server;

import android.content.Context;
import android.os.Looper;
import android.os.HandlerThread;
import android.util.Log;

import java.io.DataOutputStream;
import java.io.IOException;
import java.lang.reflect.Method;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.util.HashMap;
import java.util.Map;

/**
 * androdesk-server —— 以 **shell(uid 2000)** 身份运行的设备端精简服务
 * （由 PC 端 `adb shell ... app_process` 拉起，不需要 root / priv-app / Shizuku）。
 *
 * 职责只有三件：造可信虚拟屏、编码 H.264 推给 PC、把 PC 的输入注入回那块屏。
 * 与源项目（MacDesk）的 GuestUserService/GuestServer 相比砍掉了：桌面、AIDL 双向绑定、
 * TextureView 直连、JPEG 传输、会话持久化 —— 因为画窗口的工作全部搬到 PC 了。
 *
 * 连接模型：一个 TCP 监听端口，客户端连上后先声明角色
 *   ROLE ctl   → 文本命令（换行分隔）
 *   ROLE vid   → 二进制 H.264 帧流（按 winId 多路复用）
 *   ROLE aud   → 音频流（P4）
 * 为什么要分连接：视频帧不能排在控制命令后面（一条 `am start` 要几百毫秒，
 * 会直接把这期间的画面全部堵住）。
 */
public final class Main {
    static final String TAG = "AdbServer";
    static String token = "";
    static final Map<Integer, Screen> SCREENS = new HashMap<>();
    // 还活着的 ctl 连接（一窗口一进程：同机可能有很多条）
    static final java.util.Set<Integer> LIVE_CONNS = new java.util.HashSet<>();
    /** 控制连接序号：用来判断某块屏是"哪个主机会话"开的（换主机会话时要清孤儿屏）。 */
    private static int connSeq = 0;
    /**
     * 视频发送端。★ 一窗口一进程之后**必须按会话分**：
     * 以前这里是全局唯一一个 sink，谁最后连上谁接管所有帧 —— 于是新开一个 App，
     * 前面那些窗口的帧全被送到新进程去（那边不认识那些 winId，直接丢），
     * 表现就是"新开一个 App，已经开着的窗口画面不动了"。
     *
     * 现在每条连接在握手时带一个会话标识：`ROLE ctl <sid>` / `ROLE vid <sid>`，
     * 屏记下自己属于哪个会话（ownerSession），帧只发给该会话的 sink。
     * 老主机（不带 sid）仍然落到 vidSink 这条全局槽位，行为不变。
     */
    static VidSink vidSink;                                  // 老协议（无会话标识）用
    static final Map<String, VidSink> VID_SINKS = new HashMap<>();
    static final Map<Integer, String> CONN_SESSION = new HashMap<>();   // connId -> sid
    /** 每条 ctl 连接的输出流：剪贴板这类"设备主动通知"要发给所有人。 */
    static final Map<Integer, DataOutputStream> CTL_OUT = new HashMap<>();

    /** 取某个会话的视频发送端；没有就退到全局那条（兼容旧主机）。 */
    static VidSink sinkFor(String session) {
        synchronized (Main.class) {
            if (session == null || session.isEmpty()) return vidSink;
            return VID_SINKS.get(session);
        }
    }
    /** 把一行文本广播给所有活着的 ctl 连接（剪贴板同步用；没有连接就丢掉）。 */
    static void broadcastCtl(String line) {
        java.util.List<DataOutputStream> outs = new java.util.ArrayList<>();
        synchronized (Main.class) {
            outs.addAll(CTL_OUT.values());
        }
        for (DataOutputStream o : outs) {
            try {
                synchronized (o) {
                    o.write((line + "\n").getBytes("UTF-8"));
                    o.flush();
                }
            } catch (Throwable ignore) {
            }
        }
    }

    /** 当前活着的 ctl 连接数：决定断连宽限期什么时候才开始（见 ROLE ctl 分支）。 */
    static int ctlClients;
    static Context ctx;

    public static void main(String[] argv) {
        int port = 27100;
        for (int i = 0; i < argv.length - 1; i++) {
            if ("--port".equals(argv[i])) port = Integer.parseInt(argv[i + 1]);
            else if ("--token".equals(argv[i])) token = argv[i + 1];
        }
        String clipSet = null;
        for (int i = 0; i < argv.length - 1; i++) {
            if ("--clip-set".equals(argv[i])) clipSet = argv[i + 1];
        }
        try {
            Looper.prepareMainLooper();
        } catch (Throwable ignore) {
        }

        ctx = systemContext();
        if (ctx == null) {
            Log.e(TAG, "拿不到 system context，退出");
            return;
        }
        // 测试/工具入口：只往剪贴板写一次就退出（用来模拟"设备侧复制了东西"，
        // 验证 设备→主机 那条链路；不起服务）
        if (clipSet != null) {
            Clip.init(ctx);
            try {
                Thread.sleep(250);       // 等 clip 线程把 ClipboardManager 建好
            } catch (InterruptedException ignore) {
            }
            boolean ok = Clip.setText(clipSet);
            Log.i(TAG, "clip-set ok=" + ok + " len=" + clipSet.length());
            try {
                Thread.sleep(150);
            } catch (InterruptedException ignore) {
            }
            System.exit(ok ? 0 : 1);
        }

        Clip.init(ctx);          // 剪贴板同步（失败不影响其它功能）
        Log.i(TAG, "start uid=" + android.os.Process.myUid() + " port=" + port
                + " token=" + (token.isEmpty() ? "无" : "有"));

        try (ServerSocket server = new ServerSocket()) {
            server.setReuseAddress(true);
            server.bind(new java.net.InetSocketAddress(
                    InetAddress.getByName("127.0.0.1"), port), 8);
            Log.i(TAG, "listen 127.0.0.1:" + port);
            while (true) {
                Socket s = server.accept();
                new Thread(() -> handle(s), "conn").start();
            }
        } catch (Throwable t) {
            Log.e(TAG, "服务异常", t);
        }
    }

    /** 与 MacDesk 相同的手法：app_process 里没有 Activity，用 ActivityThread 拿系统 Context。 */
    private static Context systemContext() {
        try {
            Class<?> at = Class.forName("android.app.ActivityThread");
            Object thread = at.getDeclaredMethod("systemMain").invoke(null);
            Method getSystemContext = at.getDeclaredMethod("getSystemContext");
            Context system = (Context) getSystemContext.invoke(thread);
            // createVirtualDisplay 会校验"调用方包名 ↔ uid"：system context 的包名是 android，
            // 而我们是 uid 2000 → 必须换成 com.android.shell 的 context，否则被拒。
            try {
                return system.createPackageContext("com.android.shell",
                        Context.CONTEXT_IGNORE_SECURITY | Context.CONTEXT_INCLUDE_CODE);
            } catch (Throwable t) {
                Log.w(TAG, "shell context 拿不到，退回 system context", t);
                return system;
            }
        } catch (Throwable t) {
            Log.e(TAG, "systemContext 失败", t);
            return null;
        }
    }

    private static void handle(Socket s) {
        try {
            s.setTcpNoDelay(true);
            java.io.BufferedReader in = new java.io.BufferedReader(
                    new java.io.InputStreamReader(s.getInputStream(), "UTF-8"));
            String hello = in.readLine();
            if (hello == null || !hello.startsWith("TOKEN ")) {
                Log.w(TAG, "缺 token，拒绝");
                s.close();
                return;
            }
            if (!hello.substring(6).trim().equals(token)) {
                Log.w(TAG, "token 不匹配，拒绝");
                s.close();
                return;
            }
            String role = in.readLine();
            Log.i(TAG, "客户端接入 role=" + role + " from=" + s.getRemoteSocketAddress());
            if (role == null) {
                s.close();
                return;
            }
            // ROLE vid [sid] / ROLE ctl [sid]：sid 是主机某个窗口进程的会话标识
            final String[] roleParts = role.trim().split("\\s+");
            final String sid = roleParts.length > 2 ? roleParts[2] : "";
            if (role.startsWith("ROLE vid")) {
                DataOutputStream out = new DataOutputStream(
                        new java.io.BufferedOutputStream(s.getOutputStream(), 1 << 16));
                synchronized (Main.class) {
                    if (sid.isEmpty()) {
                        vidSink = new VidSink(out);
                    } else {
                        VID_SINKS.put(sid, new VidSink(out));
                        vidSink = VID_SINKS.get(sid);   // 兜底：老屏没记会话时也能出画
                    }
                }
                // 视频连接只写不读：挂着就够了，断开时由发送失败感知
                while (!s.isClosed()) {
                    Thread.sleep(500);
                }
                synchronized (Main.class) {
                    if (!sid.isEmpty()) VID_SINKS.remove(sid);
                }
                Log.i(TAG, "视频连接关闭 sid=" + sid);
                return;
            }
            if (role.startsWith("ROLE ctl")) {
                synchronized (Main.class) {
                    ++ctlClients;
                }
                cancelGrace();
                final int connId = ++connSeq;
                // ★ 一窗口一进程之后，同一台设备上会**同时**存在多条 ctl 连接（每个 App 一个进程）。
                //   所以必须记住"哪些连接还活着"：孤儿屏的判据是"拥有它的连接已经没了"，
                //   而不是"它不属于最新那条连接"（旧判据会把别人正在用的屏收掉）。
                synchronized (Main.class) {
                    LIVE_CONNS.add(connId);
                    CONN_SESSION.put(connId, sid);
                }
                // 换了一个主机会话：上一个会话开过、这个会话没认领的屏，8s 后释放。
                // 为什么需要：主机被 kill 掉再秒级重启时，cancelGrace() 会救活所有旧屏，
                // 旧的孤儿屏继续编码并通过新连接推帧 —— 主机拿着没有 CSD 的流解出一堆
                // `non-existing PPS 0 referenced`，而用户看到的窗口反而可能一直黑着。
                scheduleOrphanSweep(connId, 8000);
                DataOutputStream out = new DataOutputStream(
                        new java.io.BufferedOutputStream(s.getOutputStream(), 4096));
                synchronized (Main.class) {
                    CTL_OUT.put(connId, out);
                }
                reply(out, "OK ready uid=" + android.os.Process.myUid());
                String line;
                while ((line = in.readLine()) != null) {
                    try {
                        Ctl.handle(line.trim(), out, connId);
                    } catch (Throwable t) {
                        Log.w(TAG, "命令失败: " + line, t);
                        reply(out, "ERR " + t.getClass().getSimpleName() + " " + t.getMessage());
                    }
                }
                Log.i(TAG, "控制连接关闭 connId=" + connId);
                synchronized (Main.class) {
                    LIVE_CONNS.remove(connId);
                    CONN_SESSION.remove(connId);
                    CTL_OUT.remove(connId);
                }
                // 它的屏如果已被用户"关窗=挂起"，要留着给下次复用；否则（进程被 kill/崩了）
                // 8s 后当孤儿释放掉，别让编码器和虚拟屏一直空转。
                scheduleOrphanSweep(0, 8000);
                int left;
                synchronized (Main.class) {
                    left = --ctlClients;
                }
                // ★ 只有**最后一个**控制连接断开才进宽限期。以前任何一个连接断开都会起定时器，
                //   于是临时探针/第二个实例一闪而退，15s 后把别人正在用的屏和 App 全释放掉。
                if (left <= 0) {
                    startGrace();      // PC 重启/切前台会造成瞬时断连，立刻释放会把 App 甩到主屏
                } else {
                    Log.i(TAG, "仍有 " + left + " 个控制连接，不进入宽限期");
                }
                return;
            }
            s.close();
        } catch (Throwable t) {
            Log.w(TAG, "连接异常: " + t);
        }
    }

    static synchronized void reply(DataOutputStream out, String line) {
        try {
            out.write((line + "\n").getBytes("UTF-8"));
            out.flush();
        } catch (Throwable ignore) {
        }
    }

    static synchronized void releaseAll() {
        for (Screen sc : SCREENS.values()) {
            sc.stopAppsOnDisplay();   // 先按屏清点杀 App：PUBLIC 屏 release 时系统会把里面的
            sc.release();             //   task 迁到主屏 —— 这就是"App 突然跑到手机上"的根因
        }
        SCREENS.clear();
        vidSink = null;
        VID_SINKS.clear();
    }

    // 断连宽限：PC 侧 15s 内重连就继续用同一批屏（不丢画面、不杀进程），超时才回收。
    private static android.os.Handler graceHandler;
    private static Runnable graceTask;

    /** 8s 后把"本会话没认领"的屏释放掉（见上面 connId 处的原因）。 */
    static void scheduleOrphanSweep(final int connId, long delayMs) {
        Thread t = new Thread(new Runnable() {
            @Override
            public void run() {
                try {
                    Thread.sleep(delayMs);
                } catch (InterruptedException ignore) {
                    return;
                }
                java.util.List<Integer> orphans = new java.util.ArrayList<>();
                synchronized (Main.class) {
                    // 判据：拥有者连接已经不在 LIVE_CONNS 里（进程没了），且这块屏**不是**被用户
                    // 主动挂起的（挂起 = 关窗，屏要留着给下次开同一个 App 复用）。
                    //
                    // 历史坑（2026-11-27 实测）：旧判据是 `sc.ownerConn != connId` + "只让最新
                    // 会话的清理生效"，单主机时代没问题；改成一窗口一进程后，每新开一个 App
                    // 都会 ++connSeq 并触发清理，8s 后把**其它所有正在用的屏**全 release 掉
                    // （日志 `孤儿屏清理 win=902 display=1120`），表现就是"新开一个 App，
                    // 前面的窗口就断掉"。
                    for (Map.Entry<Integer, Screen> e : SCREENS.entrySet()) {
                        Screen sc = e.getValue();
                        if (sc == null) continue;
                        if (LIVE_CONNS.contains(sc.ownerConn)) continue;   // 主人还活着
                        if (sc.isSuspended()) continue;                    // 挂起 = 刻意保留
                        orphans.add(e.getKey());
                    }
                }
                for (int id : orphans) {
                    Screen sc;
                    synchronized (Main.class) {
                        sc = SCREENS.get(id);
                        if (sc == null) continue;
                        if (LIVE_CONNS.contains(sc.ownerConn) || sc.isSuspended()) continue;
                        SCREENS.remove(id);
                    }
                    Log.i(TAG, "孤儿屏清理 win=" + id + " display=" + sc.displayId);
                    try {
                        sc.stopAppsOnDisplay();
                    } catch (Throwable ignore) {
                    }
                    try {
                        sc.release();
                    } catch (Throwable ignore) {
                    }
                }
            }
        }, "orphan-sweep");
        t.setDaemon(true);
        t.start();
    }

    static synchronized void startGrace() {
        if (SCREENS.isEmpty()) return;
        if (graceHandler == null) {
            HandlerThread ht = new HandlerThread("grace");
            ht.start();
            graceHandler = new android.os.Handler(ht.getLooper());
        }
        if (graceTask != null) graceHandler.removeCallbacks(graceTask);
        graceTask = Main::releaseAll;
        graceHandler.postDelayed(graceTask, 15000);
        Log.i(TAG, "进入断连宽限期 15s（超时=结束 App + 释放屏）");
    }

    static synchronized void cancelGrace() {
        if (graceHandler != null && graceTask != null) {
            graceHandler.removeCallbacks(graceTask);
            Log.i(TAG, "宽限期内重连，保留现有虚拟屏");
        }
        graceTask = null;
    }

    /** 视频帧出口：有界队列 + 丢最旧帧（绝不让编码线程等网络）。 */
    static final class VidSink {
        private final DataOutputStream out;
        private final Object lock = new Object();
        private boolean dead;
        private long dropped;

        VidSink(DataOutputStream out) {
            this.out = out;
        }

        /** 旋转变化：'R' + int winId + int rot（9 字节）。单独一种包，不碰帧头格式。 */
        void sendRot(int winId, int rot) {
            synchronized (lock) {
                if (dead) return;
                try {
                    out.writeByte('R');
                    out.writeInt(winId);
                    out.writeInt(rot);
                    out.flush();
                } catch (Throwable t) {
                    dead = true;
                    Log.w(TAG, "视频连接断开（rot）", t);
                }
            }
        }

        void send(int winId, int flags, long ptsUs, byte[] payload, int len) {
            synchronized (lock) {
                if (dead) return;
                try {
                    out.writeByte('V');
                    out.writeInt(winId);
                    out.writeInt(flags);
                    out.writeLong(ptsUs);
                    out.writeInt(len);
                    out.write(payload, 0, len);
                    out.flush();
                } catch (Throwable t) {
                    dead = true;
                    Log.w(TAG, "视频连接断开", t);
                    return;
                }
                if (++dropped % 300 == 0) {
                    // 心跳日志：PC 端可据此判断链路是否在走
                    Log.i(TAG, "frames=" + dropped);
                }
            }
        }

        boolean dead() {
            synchronized (lock) {
                return dead;
            }
        }
    }
}