// SystemMenuWatcher —— 旁听"用户是否打开了系统开始菜单"，据此联动弹出我们的菜单。
//
// 为什么不能用窗口事件：Cinnamon 的面板与开始菜单都是合成器（Muffin）里的 St actor，
// **不是 X11 窗口**（实测按 Super 前后窗口数不变），所以 SubstructureNotify 之类的
// "新窗口出现"事件根本不会发生。
//
// 可行的通道是 XInput2 的 **raw events**：它来自设备层，不受任何 grab 影响，
// 因此我们能"旁听"Super 键（133/134）与面板上的点击，却不会抢走按键（Cinnamon 照常收到）。
//
// 但"按了 Super"不等于"菜单打开了"（Super 也是组合键的修饰键）。所以再加一道**像素验证**：
// 每隔 500ms 抓左下角一条屏幕带，和当前状态对应的基线做差 —— 差值只取"实心格"（整格几乎全变），
// 再取最大连通块。变化块必须"贴着左下角、尺寸够大"才认定系统菜单真的开了；
// 它同时给出菜单的右边界，我们把菜单贴在右侧。
// （实心格是为了滤掉下面终端/视频的逐帧刷新：实测逐像素 min/max 会把采样带整条判成变化。）
#pragma once

#include <QPoint>
#include <QRect>
#include <QObject>

#include "CinnamonMenuProbe.h"

class QSocketNotifier;
class QTimer;
// 只用结构标签前向声明：X11 的 Display / XImage typedef 会和 Qt 的头撞名
struct _XDisplay;
struct _XImage;

namespace ad {

class SystemMenuWatcher : public QObject {
    Q_OBJECT
public:
    enum class State { Unknown, Closed, Open };   // 双基线对账的状态

public:
    explicit SystemMenuWatcher(QObject *parent = nullptr);
    ~SystemMenuWatcher() override;

    bool valid() const { return m_probe || (m_dpy != nullptr && m_kbd >= 0); }
    void start();
    void stop();
    // 我们的菜单也是屏幕上的画面，会污染对账。我们的菜单弹在系统菜单**右侧**，
    // 所以把这条右边界以左的列排除掉即可 —— 既不用停止检测，也能照常检出"系统菜单关闭"。
    void setIgnoreFromX(int screenX) { m_ignoreFromX = screenX; }
    void setPaused(bool paused) { m_paused = paused; }

    // 手动跑一次判定（Super/点击这类"提示"到达时立刻做，不用等下一个 tick）
    void tickNow();
    void refreshBaseline();           // = tickNow（旧名字，语义更直白）
    QRect measureOpenMenu();          // 一次性测量（调试/回归用）
    bool baselineLooksClean();        // 当前认为系统菜单没开
    bool systemMenuOpen() const { return m_state == State::Open; }
    QRect measuredMenu() const { return m_lastMenuRect; }

signals:
    void superReleased();
    void menuButtonClicked();
    void escapeReleased();
    // 设备层的原始点击/滚轮。**这是绕开 grab 的唯一通道**：系统菜单开着时有全局
    // pointer grab，落在我们菜单上的滚轮/点击根本到不了我们的窗口，只能靠 XI2 raw 旁听
    // 再自己转发一次（否则用户看到的就是"菜单滚不动、点哪都像点了第一行"）。
    void rawClick(const QPoint &screenPos);
    void rawWheel(const QPoint &screenPos, int steps);   // steps>0 = 向上
    // 系统菜单真的开了/关了（双基线对账的结论，不是猜的）。opened 带测到的菜单矩形。
    void menuOpened(const QRect &systemMenuRect);
    void menuClosed();
    void unavailable(const QString &why);

private:
    void pump();
    void enablePixelFallback();          // Cinnamon 探针不可用时才启用（像素对账代价高且易误判）
    bool grabStrip(struct _XImage **out);
    // 最大实心变化块（含尺寸过滤），菜单矩形直接从它来
    QRect diffRegion(struct _XImage *a, struct _XImage *b) const;
    void tick();
    bool isMenuShape(const QRect &d);

    struct _XDisplay *m_dpy = nullptr;
    CinnamonMenuProbe *m_probe = nullptr;      // 首选通道（权威，精确到像素几何）
    bool m_pixelMode = false;                  // 探针不可用 → 退回采样带对账
    int m_kbd = -1, m_ptr = -1;
    int m_evBase = 0;
    QSocketNotifier *m_notifier = nullptr;
    QTimer *m_baselineTimer = nullptr;

    // 双基线：Closed 时持"菜单关"的画面，Open 时另存一张"菜单开"的画面。
    // 只做一张基线会被入场动画和"Super 有时是关闭"骗到（实测过）。
    struct _XImage *m_closedBase = nullptr;
    struct _XImage *m_openBase = nullptr;
    State m_state = State::Unknown;
    QRect m_lastMenuRect;
    QRect m_stripRect;                          // 采样带的屏幕坐标
    int m_panelTop = 0;                         // 面板上沿（= 工作区底部）
    bool m_paused = false;
    int m_ignoreFromX = -1;
};

} // namespace ad
