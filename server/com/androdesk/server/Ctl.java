package com.androdesk.server;

import android.util.Log;

import java.io.DataOutputStream;

/**
 * 控制命令分发。命令全部是**文本行**（人能读、能 grep、出问题时可以手工 telnet 复现）。
 *
 *   OPEN   <winId> <w> <h> <dpi> <pkg> <activity> <userId>
 *   LAUNCH <winId>                    重新把 App 拉到它的屏上
 *   CLOSE  <winId>                    关窗 = 挂起（不杀进程、不释放屏）
 *   RESUME <winId>                    恢复挂起
 *   STOP   <winId>                    结束 App + 释放屏（真销毁）
 *   DPI    <winId> <dpi>
 *   ROT    <winId> <-1|0|1>      设方向：-1=自动（跟随 App）、 0=竖屏、 1=横屏（照 MacDesk）
 *   TOUCH  <winId> <act 0/1/2> <x> <y> <downTime> <isMouse 0/1>
 *   MULTI  <winId> <act> <actionIndex> <downTime> <id:x:y> ...   （双指/多指）
 *   MOUSE  <winId> <act 0..4> <x> <y> <buttonState> <meta> <vscroll> <hscroll> [actionButton]
 *          act: 0=hover 1=down 2=up 3=move 4=scroll；actionButton 缺省 = buttonState
 *   UMOUSE <winId> <buttons 0..31> <dx> <dy> <vwheel> <hwheel>   （uhid 真鼠标的相对位移）
 *   KEY    <winId> <act 0/1> <keyCode> <meta> [repeat]
 *   POWER  on|off                    （灭/亮**物理面板**，scrcpy 同款：只改面板电源，不动 Doze）
 *   POWERSTATE                       回一句当前屏态（on/off/unknown，给主机那个开关用）
 *   KMODE  <winId> <0|1>            键盘输入模式：0=真键盘(uhid)、1=注入（每个 App 可单独选）
 *   MMODE  <winId> <0|1|2>          鼠标模式：0=触摸 1=注入鼠标 2=真鼠标(uhid 相对模式)
 *   NOTIF  <winId>                  展开通知栏（鼠标第 5 键 / mouse-bind 用）
 *   UHIDDIAG <winId>                回一行 OK uhid kb=.. mouse=.. port=.. assoc=.. writes=.. errs=.. node=..
 *   TEXT   <winId> <b64utf8>        文本注入（主机侧输入法组字结果）
 *   IMEPOLICY <winId> <0|1|2>       改这块屏的 IME 显示策略（0=屏内 1=默认屏 2=不显示）
 *   IMEDIAG <winId>                 打印这块屏的 IME 策略 + 输入法连接状态（排查"调不出键盘"）
 *   PUSHIMG <winId> <b64png>        主机剪贴板里的图片 → 手机相册目录（回 OK img <winId> <path> <bytes>）
 *   IMEHARD <0|1>                   写 Settings.Secure.SHOW_IME_WITH_HARD_KEYBOARD（硬键盘时也弹软键盘）
 *   SHELL  <命令原文>                 （调试用，白名单式执行）
 */
final class Ctl {
    private static final String TAG = "AdbServer";

    static void handle(String line, DataOutputStream out, int connId) throws Exception {
        if (line.isEmpty()) return;
        String[] p = line.split(" ");
        switch (p[0]) {
            case "PING":
                // 回显两端时间戳：主机靠它估 clockOffset，才能把帧头里的 pts（System.nanoTime
                // 时基）换算成主机单调时钟，从而把「设备编码完成 → 主机收到」这一段单独量出来。
                // 兼容老格式：带参数才回显，避免旧主机解析出错。
                if (p.length >= 2) {
                    Main.reply(out, "OK pong " + System.nanoTime() + " " + p[1]);
                } else {
                    Main.reply(out, "OK pong");
                }
                break;
            case "OPEN": {
                int id = Integer.parseInt(p[1]);
                int w = Integer.parseInt(p[2]);
                int h = Integer.parseInt(p[3]);
                int dpi = Integer.parseInt(p[4]);
                String pkg = p[5];
                String act = p[6];
                int user = p.length > 7 ? Integer.parseInt(p[7]) : 0;
                // ★ 同一个 winId 可能已经有屏：PC 端在断连宽限期内重连时会为持久化的窗口
                //   重发 OPEN。以前这里无条件 new Screen + put，等于同时存在两个编码器实例
                //   （qcom 并发硬件编码器只有 1~2 个）→ codec.start() 抛 CodecException，
                //   失败分支又把**旧屏**从登记表里 remove 掉 → 旧编码器/虚拟屏彻底泄漏，
                //   之后所有 App 都开不出来（实测 2026-11-23 23:50）。
                Screen existing;
                synchronized (Main.class) {
                    existing = Main.SCREENS.get(id);
                }
                if (existing != null) {
                    existing.ownerConn = connId;      // 复用即认领：孤儿清理不能把它收走
                    // 换主了：帧要改成发给**这个**会话的 vid 连接（一窗口一进程，每条会话一个 sink）
                    existing.ownerSession = Main.CONN_SESSION.containsKey(connId)
                            ? Main.CONN_SESSION.get(connId) : "";
                    if (existing.matches(w, h, dpi, pkg, act, user)) {
                        // 规格一致：直接复用这块屏，只把 App 重新拉到前台
                        Log.i(TAG, "OPEN 复用已有虚拟屏 id=" + id + " display=" + existing.displayId
                                + " pkg=" + pkg);
                        // ★ 必须解挂起：上一任主机的窗口是"关窗=挂起"(CLOSE)走的，屏还停在
                        //   suspended=true（编码照跑、帧丢弃）。不复位的话新窗口能拿到 CSD 却
                        //   一帧都收不到 —— 表现就是"重开 App 黑屏、8 秒后提示没有画面"。
                        existing.setSuspended(false);
                        try {
                            existing.launch();
                            // 新连接没有 CSD：补发 + 立刻要 IDR，否则要等 1s 的 GOP 才有画面
                            existing.resendCsdAndKeyframe();
                            // 服务重启过的话这块屏的 uhid 键盘已经随进程没了，重建一个
                            existing.ensureUhid();
                        } catch (Throwable t) {
                            Main.reply(out, "ERR launch_failed " + t.getClass().getSimpleName()
                                    + " " + t.getMessage());
                            return;
                        }
                        Main.reply(out, "OK open " + id + " display=" + existing.displayId
                                + " reused=1 uhid=" + (existing.uhidOk ? 1 : 0)
                                + " sb=" + existing.statusBarPx);
                        return;
                    }
                    // 规格变了：先把旧的彻底释放，再建新的（否则又是两个实例）
                    Log.i(TAG, "OPEN 规格变化 → 释放旧屏 id=" + id);
                    synchronized (Main.class) {
                        Main.SCREENS.remove(id);
                    }
                    existing.release();
                }
                Screen sc = new Screen(id, w, h, dpi, pkg, act, user);
                sc.ownerConn = connId;      // 归属本次会话（孤儿清理用）
                sc.ownerSession = Main.CONN_SESSION.containsKey(connId)
                        ? Main.CONN_SESSION.get(connId) : "";
                synchronized (Main.class) {
                    Main.SCREENS.put(id, sc);
                }
                try {
                    sc.start();
                } catch (Throwable t) {
                    // 半途失败必须把资源和登记都收掉，否则残留一块没人管的虚拟屏。
                    // 注意只移除"自己这一块"，别把别人的登记挤掉（历史 bug 来源）。
                    sc.release();
                    synchronized (Main.class) {
                        if (Main.SCREENS.get(id) == sc) Main.SCREENS.remove(id);
                    }
                    Log.e(TAG, "OPEN 失败 id=" + id + " " + w + "x" + h + " pkg=" + pkg, t);
                    Main.reply(out, "ERR start_failed " + t.getClass().getSimpleName() + " " + t.getMessage());
                    return;
                }
                sc.launch();
                Main.reply(out, "OK open " + id + " display=" + sc.displayId
                        + " sb=" + sc.statusBarPx);
                break;
            }
            case "LAUNCH": {
                // 主机的「重启 App」——必须 force-stop 再 start，否则只是 no-op（见 Screen.restart）
                Screen sc = screen(p[1]);
                if (sc != null) sc.restart();
                break;
            }
            case "CLOSE": {
                Screen sc = screen(p[1]);
                if (sc != null) sc.setSuspended(true);
                break;
            }
            case "RESUME": {
                Screen sc = screen(p[1]);
                if (sc != null) sc.setSuspended(false);
                break;
            }
            case "USERS": {
                // pm list users → UserInfo{999:MultiApp:13}
                String dump = Screen.sh1("pm list users");
                int n = 0;
                for (String ul : dump.split("\n")) {
                    int a = ul.indexOf('{'), b = ul.indexOf(':', a + 1), c = ul.indexOf(':', b + 1);
                    if (a < 0 || b < 0) continue;
                    String id = ul.substring(a + 1, b).trim();
                    String name = c > b ? ul.substring(b + 1, c)
                            : ul.substring(b + 1, Math.min(ul.length(), ul.indexOf('}', b + 1)));
                    if (id.isEmpty() || !id.matches("\\d+")) continue;
                    Main.reply(out, "USER " + id + " " + name.trim());
                    n++;
                }
                Main.reply(out, "END users " + n);
                break;
            }
            case "APPS": {
                // 可启动 App 清单：label 走 base64（中文/空格都不能破坏行协议）
                final int uid = userIdOf(p);
                java.util.List<String[]> apps = Apps.list(uid);
                // 回复里必须带 user：客户端可能并发请求多个 user，靠"最后一次请求"记会串行错位
                Main.reply(out, "APPS " + apps.size() + " " + uid);
                for (String[] a : apps) {
                    Main.reply(out, "APP " + a[0] + " " + a[1] + " "
                            + android.util.Base64.encodeToString(
                            a[2].getBytes("UTF-8"), android.util.Base64.NO_WRAP));
                }
                Main.reply(out, "END apps " + uid);
                break;
            }
            case "ICON": {
                // 图标：PackageManager 直接拿（比 adb 拉 APK 再解 zip 简单可靠）
                byte[] png = Apps.icon(p[1], p.length > 2 ? Integer.parseInt(p[2]) : 96);
                if (png == null) {
                    Main.reply(out, "ICON " + p[1] + " -");
                } else {
                    String b64 = android.util.Base64.encodeToString(png, android.util.Base64.NO_WRAP);
                    Main.reply(out, "ICON " + p[1] + " " + b64);
                }
                break;
            }
            case "CLIPSET": {
                // 主机复制了东西 → 写进设备剪贴板（手机上任一 App 长按粘贴就能用）
                String text = p.length > 1 ? Clip.unb64(p[1]) : null;
                if (text == null) {
                    Main.reply(out, "ERR clip_bad_b64");
                    break;
                }
                boolean ok = Clip.setText(text);
                Main.reply(out, ok ? "OK clipset" : "ERR clip_unavailable");
                break;
            }
            case "CLIPGET": {
                String text = Clip.getTextSync();
                Main.reply(out, "CLIP " + (text == null ? "-" : Clip.b64(text)));
                break;
            }
            case "PUSHIMG": {
                // 主机在 App 窗口按 Ctrl+V、而宿主剪贴板里是**图片**（没有可同步的文本）→ 把图片
                // 落到手机相册目录，用户在 App 的“从相册选图”里就能直接找到。
                // 为什么走 ctl 单行 base64：剪贴板图片典型 <2MB，而 ctl 不是热路径（视频走 vid、
                // 触摸只是一行小命令），不值得为它再开一条通道。
                if (p.length < 3) {
                    Main.reply(out, "ERR img_args");
                    break;
                }
                final int winId = Integer.parseInt(p[1]);
                byte[] png = null;
                try {
                    png = android.util.Base64.decode(p[2], android.util.Base64.DEFAULT);
                } catch (Throwable t) {
                    Log.w(TAG, "PUSHIMG: base64 解码失败", t);
                }
                if (png == null || png.length == 0) {
                    Main.reply(out, "ERR img_bad_b64 win=" + winId);
                    break;
                }
                String path = Clip.saveImage(png);
                Main.reply(out, path == null
                        ? ("ERR img_save win=" + winId)
                        : ("OK img " + winId + " " + path + " " + png.length));
                break;
            }
            case "STOPALL": {
                Main.cancelGrace();
                Main.releaseAll();
                Main.reply(out, "OK stopall");
                break;
            }
            case "LIST": {
                StringBuilder sb = new StringBuilder("OK list");
                synchronized (Main.class) {
                    for (Screen sc : Main.SCREENS.values()) {
                        sb.append(" | ").append(sc.winId).append(' ').append(sc.w).append('x')
                          .append(sc.h).append('@').append(sc.dpi).append(' ').append(sc.pkg)
                          .append(' ').append(sc.displayId);
                    }
                }
                Main.reply(out, sb.toString());
                break;
            }
            case "STOP": {
                Screen sc;
                synchronized (Main.class) {
                    sc = Main.SCREENS.remove(Integer.parseInt(p[1]));
                }
                if (sc != null) {
                    sc.stopAppsOnDisplay();
                    sc.release();
                }
                break;
            }
            case "ROT": {
                // ROT <win> <-1|0|1>：设方向。三档语义完全照 MacDesk：
                //   -1 = 自动（fixed-to-user-rotation default + user-rotation free，跟随 App）
                //    0 = 竖屏 / 1 = 横屏（enabled + lock 0|1）
                Screen sc = screen(p[1]);
                if (sc != null) sc.setRotationMode(Integer.parseInt(p[2]));
                break;
            }
            case "RESIZE": {
                Screen sc = screen(p[1]);
                if (sc != null) sc.resize(Integer.parseInt(p[2]), Integer.parseInt(p[3]),
                                          Integer.parseInt(p[4]));
                break;
            }
            case "PARAM": {
                // PARAM <win> <kbps> <fps>
                Screen sc = screen(p[1]);
                if (sc == null) break;
                sc.setParams(Integer.parseInt(p[2]), Integer.parseInt(p[3]));
                break;
            }
            case "DPI": {
                Screen sc = screen(p[1]);
                if (sc != null) sc.setDpi(Integer.parseInt(p[2]));
                break;
            }
            case "POWER": {
                // 让设备“屏幕体感”跟 scrcpy 一致：Alt+O 把面板灭了，但系统仍认为屏是 ON，
                // 虚拟屏里的 App 继续合成 —— 不能用 KEYCODE_SLEEP/POWER，那会把设备弄进 doze。
                boolean on = p.length > 1 && "on".equalsIgnoreCase(p[1]);
                String err = Screen.setDisplayPower(on);
                Main.reply(out, err == null ? "OK power " + (on ? "on" : "off")
                                            : "ERR power " + err);
                break;
            }
            case "KMODE": {
                Screen sc = screen(p[1]);
                if (sc == null) break;
                sc.setKeyMode(Integer.parseInt(p[2]));
                Main.reply(out, "OK kmode " + sc.keyMode);
                break;
            }
            case "MMODE": {
                Screen sc = screen(p[1]);
                if (sc == null) break;
                sc.setMouseMode(Integer.parseInt(p[2]));
                Main.reply(out, "OK mmode " + sc.mouseMode + " uhidmouse=" + (sc.uhidMouseOk ? 1 : 0));
                break;
            }
            case "UHIDDIAG": {
                // 排查"设备建起来了但没事件"：kb/mouse 在不在、绑屏成不成、写了多少、失败多少、evdev 节点号
                Screen sc = screen(p[1]);
                if (sc == null) break;
                Main.reply(out, "OK uhid " + sc.uhidDiag());
                break;
            }
            case "NOTIF": {
                // 鼠标第 5 键 / mouse-bind 的通知栏：走 shell 的 statusbar 命令（shell 有权限，
                // 比自己反射 StatusBarManager 稳）。与 scrcpy 的 expandNotificationPanel 等价。
                Screen sc = screen(p[1]);
                if (sc == null) break;
                Screen.sh("cmd statusbar expand-notifications");
                Main.reply(out, "OK notif");
                break;
            }
            case "TEXT": {
                Screen sc = screen(p[1]);
                if (sc == null) break;
                String b64 = line.substring(line.indexOf(' ', line.indexOf(' ') + 1) + 1);
                String txt = new String(android.util.Base64.decode(b64, android.util.Base64.NO_WRAP),
                                        java.nio.charset.StandardCharsets.UTF_8);
                boolean ok = Inject.text(sc.displayId, txt);
                Main.reply(out, ok ? "OK text" : "ERR text 部分字符无映射");
                break;
            }
            case "IMEPOLICY": {
                Screen sc = screen(p[1]);
                if (sc == null) break;
                int policy = Integer.parseInt(p[2]);
                Main.reply(out, sc.setImePolicy(policy) ? "OK imepolicy " + policy
                                                        : "ERR imepolicy 设置失败");
                break;
            }
            case "IMEDIAG": {
                // 排查"调不出输入法"：策略是不是 local、输入法有没有真的连上/显示
                Screen sc = screen(p[1]);
                if (sc == null) break;
                Main.reply(out, "OK imediag " + sc.imeDiag());
                break;
            }
            case "IMEHARD": {
                // 有些输入法在"检测到硬件键盘"时不弹软键盘；这个开关能让它照样弹。
                // 默认不动用户设置，只在显式调用时写。
                boolean on = p.length > 1 && "1".equals(p[1]);
                Screen.setShowImeWithHardKeyboard(on);
                Main.reply(out, "OK imehard " + (on ? "1" : "0"));
                break;
            }
            case "POWERSTATE": {
                // 主机那个「屏幕 开/关」开关靠它回读：dumpsys 看不到 SurfaceControl 设的
                // 面板电源（实测：灭了之后 mScreenState 依旧 ON），所以以太服务自己记的为准。
                Main.reply(out, "OK powerstate " + Screen.powerState());
                break;
            }
            case "TOUCH": {
                Screen sc = screen(p[1]);
                if (sc == null) break;
                int act = Integer.parseInt(p[2]);
                float x = Float.parseFloat(p[3]);
                float y = Float.parseFloat(p[4]);
                // downTime 由 Screen 统一维护（宿主发 0 时尤其重要）：整个手势必须同一个
                // downTime，否则手势识别器（ScaleGestureDetector/VelocityTracker/长按）判定异常。
                long dt = sc.downTimeFor(act);
                boolean isMouse = p.length > 6 && "1".equals(p[6]);
                boolean ok = isMouse
                        ? Inject.mouse(sc.displayId, act == 0 ? 1 : (act == 2 ? 2 : 3), x, y, 1, 0, 0, 0, 1)
                        : Inject.touch(sc.displayId, act, x, y, dt);
                if (!ok) Log.w(TAG, "注入失败 win=" + sc.winId + " act=" + act);
                break;
            }
            case "MULTI": {
                Screen sc = screen(p[1]);
                if (sc == null) break;
                int act = Integer.parseInt(p[2]);
                int actionIndex = Integer.parseInt(p[3]);
                // 多指的 downTime 同样由 Screen 维护，但**只有 ACTION_DOWN(0) 才开新手势**。
                // 踩过的坑：这里曾把 POINTER_DOWN(5) 也当成新手势起点 → downTime 在一次手势
                // 中途变了 → InputDispatcher 认为事件流不一致，整串多指事件被丢弃
                // （实测：宿主发了 277 条 MULTI，探针一条 ptrs=2 都没收到，而单指正常）。
                long dt = sc.downTimeFor(act);
                int n = p.length - 5;
                int[] ids = new int[n];
                float[] xs = new float[n];
                float[] ys = new float[n];
                for (int i = 0; i < n; i++) {
                    String[] t = p[5 + i].split(":");
                    ids[i] = Integer.parseInt(t[0]);
                    xs[i] = Float.parseFloat(t[1]);
                    ys[i] = Float.parseFloat(t[2]);
                }
                Inject.touchMulti(sc.displayId, act, actionIndex, ids, xs, ys, dt);
                break;
            }
            case "MOUSE": {
                Screen sc = screen(p[1]);
                if (sc == null) break;
                int buttonState = Integer.parseInt(p[5]);
                // 第 9 个参数是 actionButton（按下/释放的是哪个键）；旧主机不给就 = buttonState
                int actionButton = p.length > 9 ? Integer.parseInt(p[9]) : buttonState;
                Inject.mouse(sc.displayId, Integer.parseInt(p[2]),
                        Float.parseFloat(p[3]), Float.parseFloat(p[4]),
                        buttonState, Integer.parseInt(p[6]),
                        Float.parseFloat(p[7]), Float.parseFloat(p[8]), actionButton);
                break;
            }
            case "UMOUSE": {
                // 真鼠标（uhid 相对模式）：位移/滚轮都是**相对量**，只能走 /dev/uhid
                Screen sc = screen(p[1]);
                if (sc == null) break;
                int buttons = Integer.parseInt(p[2]);
                float dx = Float.parseFloat(p[3]);
                float dy = Float.parseFloat(p[4]);
                float vw = p.length > 5 ? Float.parseFloat(p[5]) : 0f;
                float hw = p.length > 6 ? Float.parseFloat(p[6]) : 0f;
                if (!Uhid.mouseAvailable(sc.displayId)) {
                    Log.w(TAG, "UMOUSE 但 uhid 鼠标不可用 win=" + sc.winId + " display=" + sc.displayId
                            + "（先发 MMODE <win> 2）");
                    break;
                }
                // 总是发一条 motion 报告：buttons 变化（尤其是“松开最后一个按钮”且不带位移）
                // 也只能靠报告传给内核，不发的话按键会卡在按下状态。
                Uhid.mouseMotion(sc.displayId, buttons, dx, dy);
                if (vw != 0f || hw != 0f) Uhid.mouseScroll(sc.displayId, vw, hw);
                break;
            }
            case "KEY": {
                Screen sc = screen(p[1]);
                if (sc == null) break;
                Inject.key(sc.displayId, Integer.parseInt(p[2]), Integer.parseInt(p[3]),
                        p.length > 4 ? Integer.parseInt(p[4]) : 0,
                        p.length > 5 ? Integer.parseInt(p[5]) : 0);
                break;
            }
            case "SHELL": {
                // 只给调试用：把 winId 之后的原文当命令执行（PC 端开发期方便验 VD/task 状态）
                Screen.sh(line.substring(Math.min(line.length(), 6)).trim());
                Main.reply(out, "OK shell");
                break;
            }
            default:
                Log.w(TAG, "未知命令: " + line);
                Main.reply(out, "ERR unknown " + p[0]);
        }
    }

    private static int userIdOf(String[] p) {
        // 位置参数就是 user：`APPS 999`。同时兼容 `APPS 0 --user 999` 的调试写法。
        if (p.length > 1 && p[1].matches("\\d+")) {
            int v = Integer.parseInt(p[1]);
            for (int i = 2; i < p.length - 1; i++) {
                if ("--user".equals(p[i])) {
                    try {
                        return Integer.parseInt(p[i + 1]);
                    } catch (Throwable ignore) {
                    }
                }
            }
            return v;
        }
        for (int i = 1; i < p.length - 1; i++) {
            if ("--user".equals(p[i])) {
                try {
                    return Integer.parseInt(p[i + 1]);
                } catch (Throwable ignore) {
                }
            }
        }
        return 0;
    }

    private static Screen screen(String idStr) {
        synchronized (Main.class) {
            return Main.SCREENS.get(Integer.parseInt(idStr));
        }
    }
}