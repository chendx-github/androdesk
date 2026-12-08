// CinnamonMenuProbe —— 直接问 Cinnamon 自己要「开始菜单开没开、在哪儿」。
//
// 为什么不用窗口事件：Cinnamon 的面板和开始菜单是合成器（Muffin）里的 St actor，
// **不是 X11 窗口**，SubstructureNotify 之类的"新窗口"事件根本不会发生。
//
// 为什么不再靠像素 diff 判断：像素对账只能在"背景基本静止"时工作。实测屏幕下方只要有一个
// 在刷新的终端/视频窗口，整条采样带都会被算成变化块（999x457），菜单矩形完全失真；
// 反方向也会漏检。而 Cinnamon 自己开了个 D-Bus 方法 org.Cinnamon.Eval，
// 可以在自己的 JS 运行时里读任意状态 —— 于是我们去问「menu@cinnamon.org 这个 applet 的
// popup 是不是 open、它的 actor 几何是多少」，这是**唯一权威**的答案（实测 isOpen 精确翻转，
// 几何 665x425@0,627 与实际位置一致）。
//
// 代价：只对 Cinnamon 有效。其它桌面（GNOME/KDE/XFCE）会 Eval 失败 → available()==false，
// 调用方退回 XInput2 + 像素对账的老路。
#pragma once

#include <QObject>
#include <QRect>
#include <QString>

class QTimer;

namespace ad {

class CinnamonMenuProbe : public QObject {
    Q_OBJECT
public:
    explicit CinnamonMenuProbe(QObject *parent = nullptr);

    // 收到过一次合法回复才算可用（D-Bus 名字不在、脚本报错都算不可用）
    bool available() const { return m_available; }
    bool open() const { return m_open; }
    QRect menuRect() const { return m_rect; }
    bool everReplied() const { return m_everReplied; }

    void start(int intervalMs = 150);
    void stop();
    void ping() { query(); }        // 立即问一次（Super 这类提示到达时用，不等下一个 tick）

signals:
    // 状态真的翻了才发：opened 带菜单矩形（几何在原屏坐标）
    void opened(const QRect &rect);
    void closed();

private:
    void query();
    void onReply(bool ok, const QString &result);

    QTimer *m_timer = nullptr;
    bool m_available = false;
    bool m_everReplied = false;
    bool m_open = false;
    QRect m_rect;
    bool m_inFlight = false;
};

} // namespace ad