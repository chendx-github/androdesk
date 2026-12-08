// DeviceSession —— 一台设备的完整会话：端口转发、server 进程、控制通道、视频通道、解码器。
//
// 一台设备一条控制连接 + 一条视频连接（视频按 winId 多路复用）。
// 为什么要两条：`am start` 这类命令在设备上要几百毫秒，如果视频帧排在它后面等发送，
// 画面就会整段卡住（MacDesk 早期把 shell 命令跑在输入路径上出过同类问题）。
#pragma once

#include "AdbBridge.h"
#include "AppTypes.h"
#include "H264Decoder.h"

#include <QByteArray>
#include <QHash>
#include <QObject>
#include <QQueue>

class QTcpSocket;

namespace ad {

class DeviceSession : public QObject {
    Q_OBJECT
public:
    DeviceSession(AdbBridge *adb, DeviceInfo dev, int portIndex, QObject *parent = nullptr);
    ~DeviceSession() override;

    const DeviceInfo &info() const { return m_dev; }
    bool connected() const { return m_ctlReady && m_vidReady; }

    // 起服务（幂等）：forward → 确认/拉起 androdesk-server → 连 ctl/vid → PING
    void start();
    void stop();

    // ---- 子进程（每个 App 一个进程）模式 ----
    // 让控制进程负责 adb forward 与设备端服务的存活，本进程只连它已经建好的端口。
    // 为什么不复用 doForward()：端口转发是全局资源，多个子进程各建一遍会互相 remove。
    void setPassive(bool on) { m_passive = on; }
    void connectExternal(int ctlPort, int vidPort);
    int ctlPort() const { return m_localCtl; }
    int vidPort() const { return m_localVid; }
    // 指定 winId 开窗：服务端的屏登记表是**全局**的（Main.SCREENS 按 winId 索引），
    // 所以跨进程必须用稳定且互不相同的 winId，否则两个 App 会互相抢屏。
    int openWindowAs(int winId, int w, int h, int dpi, const QString &pkg,
                     const QString &activity, int userId = 0);

    // ---- 手机端受控端（androdesk-server）----
    // 手动重启：kill 旧进程 → 重新 push dex → setsid 拉起 → 重连。
    // 用在"手机刚重启/刚插上/服务端崩了"这三种场景；自动路径是 start() 里的 ensureServer()。
    void restartServer();
    // 健康检查（幂等）：设备在线但既没连上、也没有重连在排 → 说明会话被拔插"冻住"了，
    // 重建一次端口转发把它救回来。由 Shell 的设备轮询调用。
    void healthCheck();
    // 设备上 androdesk-server 进程是否活着（pidof 的结果，最近一次探测）
    bool serverAlive() const { return m_serverAlive; }
    // 拉不起来时的原因（缺 dex / 缺 token / push 失败 / 启动命令失败），空 = 没出问题
    QString serverNote() const { return m_serverNote; }

    // ---- 窗口/虚拟屏 ----
    int openWindow(int w, int h, int dpi, const QString &pkg, const QString &activity,
                   int userId = 0);
    void suspendWindow(int winId);
    void resumeWindow(int winId);
    // 重启 App：设备侧 `am start -W --display <id> -n pkg/act`（虚拟屏不重建，task 还在同一块屏）
    void relaunch(int winId);
    void stopWindow(int winId);
    void stopAll();       // 退出时调用：结束 App + 释放屏（崩溃时不调用，由设备侧宽限期兜底）
    void setDpi(int winId, int dpi);
    // 改分辨率：设备侧 vd.resize + 重建编码器。CSD 会重发，所以这里先把解码流重置，
    // 否则旧 SPS/PPS 配着新尺寸的帧会花屏。
    void resizeWindow(int winId, int w, int h, int dpi);
    // 设方向（三档照 MacDesk）：-1=自动（跟随 App，平台 free）、0=竖屏、1=横屏（平台 lock）。
    // 之后平台自己转屏 → 设备发 'R' 包 → 宿主旋纹理 + 交换窗口长宽，不再靠交换 VD 宽高。
    void setRotationMode(int winId, int mode);
    // 画质：码率(kbps) + 目标帧率（编码器支持运行时改，不用重建）
    void setParams(int winId, int kbps, int fps);
    // 物理面板灭/亮（scrcpy 的 Alt+O / Alt+Shift+O）：不释放屏、不影响帧流
    void setScreenPower(bool on);
    // 键盘输入模式：true = 设备侧 uhid 真键盘、false = 注入（每个 App 可单独选）
    void setKeyMode(int winId, bool uhid);
    // 鼠标模式：0=触摸 1=注入鼠标 2=真鼠标(uhid)。设备侧据此建/拆 UHID 鼠标、
    // 以及决定 MOUSE 命令按什么 source 注入。
    void setMouseMode(int winId, int mode);
    // 回读屏态（设备侧服务记得自己设过什么；dumpsys 看不到 SurfaceControl 的面板电源）
    void requestScreenPowerState();
    // ---- 剪贴板 ----
    // 主机→设备：等价于"我在手机上复制了这段"（手机上任一 App 长按粘贴就能用）
    void setDeviceClipboard(const QString &text);
    // 设备→主机：主动问一次（自动同步靠服务端推送 CLIP，这个只用于调试/兜底）
    void requestDeviceClipboard();
    // 主机剪贴板里的**图片** → 手机相册目录（Pictures/androdesk）。
    // 为什么不用 setDeviceClipboard 的文本通道：p? 图片不能当文本发，也不该偷改用户剪贴板；
    // 用户按 Ctrl+V 的意图是"把图给手机"，落到相册目录后 App 自己的选图器就能找到。
    void pushImage(int winId, const QByteArray &png);

    // 这块虚拟屏的状态栏高度（像素；设备随 OK open 报回来，已按该屏 dpi 换算）。
    // 主机靠它把顶部那条系统装饰从画面里裁掉——留在窗口里就是纯浪费。
    int statusBarPx(int winId) const { return m_statusBarPx.value(winId, 0); }

    // ---- 应用目录（异步；结果走信号回 UI 线程） ----
    void requestUsers();            // 分身用户列表（要知道向哪些 user 拉应用）
    void requestApps(int userId = 0);
    void requestIcon(const QString &pkg, int size = 96);

    // ---- 输入（guest 逻辑坐标，已是那块虚拟屏的像素） ----
    void touch(int winId, int action, double x, double y, qint64 downTimeMs, bool isMouse = false);
    // 多指注入（双指缩放的底层通道，设备侧 Ctl.MULTI → Inject.touchMulti）：
    //   action 0=DOWN 1=MOVE 2=UP 5=POINTER_DOWN 6=POINTER_UP；actionIndex 是"哪一根手指"
    void touchMulti(int winId, int action, int actionIndex, qint64 downTimeMs,
                    const QList<int> &ids, const QList<float> &xs, const QList<float> &ys);
    // 注入鼠标：action 0=hover 1=down 2=up 3=move 4=scroll；actionButton 只在按下/抬起有意义
    // （设备侧缺省就拿 buttonState 猜，兼容不发这一段的老主机）。
    void mouse(int winId, int action, double x, double y, int buttonState = 1, int meta = 0,
               double vscroll = 0, double hscroll = 0, int actionButton = -1);
    // 真鼠标（uhid 相对模式）：只发增量。滚轮给浮点，设备侧做残差累积（否则慢速滚会丢格）。
    void mouseUhid(int winId, int buttons, int dx, int dy, double vwheel, double hwheel);
    // 展开通知栏（鼠标第 5 键的 mouse-bind）：设备侧 StatusBarManager，主机没有等价手段。
    void notif(int winId);
    // repeat：注入档透传给 KeyEvent.repeat（长按重复靠它）；uhid 档主机不会发重复事件。
    void key(int winId, int action, int keyCode, int meta = 0, int repeat = 0);
    // 文本注入（本机输入法组字结果）：设备侧按 KeyCharacterMap 转成按键序列再注入。
    // 局限：CJK 字符在 VIRTUAL_KEYBOARD 里没有映射，会失败（服务端回 ERR）。
    void text(int winId, const QString &utf8);

    QImage frame(int winId) const;
    // 统计用：本帧字节到达主机的单调时钟时刻 / 设备编码→到达的毫秒数（-1 = 未知）
    qint64 frameArrivalNs(int winId) const;
    double frameWireMs(int winId) const;
    bool hasFrame(int winId) const;
    int frameWidth(int winId) const;
    int frameHeight(int winId) const;
    double lastFrameArrival(int winId) const;
    quint64 frameCount(int winId) const;
    double frameFps(int winId) const;      // 1 秒滑窗实测帧率（内容驱动的编码器：静止时本来就低）

signals:
    void readyChanged(bool ready);
    // 受控端状态：alive=进程活着；note=失败原因（空表示正常）
    void serverState(const QString &serial, bool alive, const QString &note);
    void frameReady(int winId);
    // 设备剪贴板变了（服务端轮询到变化后推过来）
    void clipboardFromDevice(const QString &text);
    // 剪贴板图片已落盘（服务端回 OK img）：path 是设备上的绝对路径，bytes 是 PNG 字节数
    void imageSaved(int winId, const QString &path, int bytes);
    void rotationChanged(int winId, int rot);   // 0..3，来自视频通道的 'R' 包
    // APPS/ICON 的回复（服务端一行一条，END apps 收尾后才发这个信号）
    void appsLoaded(const QString &serial, int userId, const QList<ad::AppEntry> &apps);
    void usersLoaded(const QString &serial, const QList<int> &users);
    void iconLoaded(const QString &pkg, const QByteArray &png);
    void logLine(const QString &line);
    // 屏态：on / off / unknown（unknown 时主机退回用 dumpsys 猜）
    void screenPowerState(const QString &state);

private:
    struct WindowStream {
        H264Decoder dec;
        QImage img;
        QByteArray csd;
        quint64 frames = 0;
        double arrivalMs = 0;
        QList<double> recentMs;            // 最近 1s 内的到达时间（算真实帧率）
        bool waitingKey = true;      // 只有拿到 IDR 才解（P 帧没有参考帧，解出来是花屏）
        qint64 arrivalNs = 0;        // 本帧字节到达主机的单调时钟时刻（算 frame_age/paint）
        double wireMs = -1;          // 设备编码完成 → 主机收到（需要 clockOffset 已估出）
        double decodeMs = -1;        // 本帧的解码 + 色彩转换耗时
        int wireLogged = 0;          // 已经打印过几次原始 wire（诊断用）
        qint64 inputNs = 0;          // 最近一次「会造成画面变化」的输入注入时刻（单调时钟）
    };

    void doForward();
    void ensureServer();
    QHash<int, int> m_statusBarPx;   // winId → 状态栏高度（设备随 OK open 报回来）
    void scheduleReconnect(const char *why);   // 连接被 adb 关掉/连不上时重来一轮
    void connectSockets();
    void onCtlReady();
    void dispatchCtlLine(const QString &line);
    void onVidReady();
    void sendCtl(const QString &cmd);
    void flushCtl();
    void markInput(int winId);

    AdbBridge *m_adb = nullptr;
    DeviceInfo m_dev;
    int m_portIndex = 0;
    int m_localCtl = 0, m_localVid = 0;
    static constexpr int DEV_PORT = 27100;

    QTcpSocket *m_ctl = nullptr;
    QTcpSocket *m_vid = nullptr;
    bool m_ctlReady = false, m_vidReady = false;
    bool m_ctlHandshook = false, m_vidHandshaked = false;

    QQueue<QString> m_ctlQueue;
    bool m_ctlBusy = false;

    // ---- 两端时钟对齐（只用于统计，不参与任何调度决策）----
    // offset = 设备 nanoTime − 主机单调时钟；用最小 RTT 的那次估计，RTT 越小误差越小。
    bool m_clockReady = false;
    double m_clockOffsetNs = 0;
    double m_bestRttNs = 1e18;
    int m_clockTries = 0;
    bool m_ptsWarned = false;

    QByteArray m_vidBuf;
    QHash<int, WindowStream *> m_streams;
    // APPS 回复是多行流：先攒着，见到 END apps 再一次性发信号
    int m_appsExpected = -1;
    int m_appsRequestedUser = 0;
    int m_appsReplyUser = 0;      // 服务端在回复里回写的 user（并发请求时才不会错位）
    QList<AppEntry> m_appsPending;
    QList<int> m_usersPending;
    int m_nextWin = 1;
    bool m_started = false;
    int m_reconnects = 0;
    // 子进程模式：不碰 adb forward / 设备端服务（那些归控制进程）
    bool m_passive = false;
    // 会话标识：控制连接与视频连接都要带上它，服务端才知道"这块屏的帧该发给谁"。
    // 一窗口一进程后同机有多条会话，没有它就只能全局一个发送端（新开 App 会把前一个的帧抢走）。
    QString m_sessionId;
    // 连续"根本没连上"的次数（ECONNREFUSED / host not found）。
    // 为什么要单独记：这类失败说明 adb forward 规则没了或服务端没起，重连几次就该重建转发，
    // 而不是像普通掉线那样等服务自己回来。
    int m_connectFails = 0;
    bool m_reconnectPending = false;
    bool m_stopAllSent = false;
    bool m_serverAlive = false;
    QString m_serverNote;
};

} // namespace ad