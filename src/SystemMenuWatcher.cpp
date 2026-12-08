#include "SystemMenuWatcher.h"

// 顺序很重要：Qt 的头必须在前（qtextstream.h 要求"在任何定义 Status 的头之前"），
// X11 的头在后（它的 Display/XImage 与 Qt 的 typedef 会撞）。
#include <QDebug>
#include <QSocketNotifier>
#include <QTimer>

#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>   // XGetImage / XDestroyImage 在这里声明
#include <X11/keysym.h>
#include <X11/extensions/XInput2.h>

#include <QVector>

#include <cstring>

namespace ad {

// 采样带几何按**实测的 Cinnamon 菜单**定：它的菜单约 475x430，左上角在 x≈183,y≈648，
// 底边贴面板上沿。所以采样带必须"高到能装下整个菜单"，且判据不能要求贴屏幕左边缘。
static constexpr int kStripH = 460;             // 从面板上沿往上 460px
static constexpr int kStripW = 1000;            // 左边起 1000px 宽
static constexpr int kStride = 2;               // 隔像素采样（省 4 倍开销，判据不受影响）
static constexpr int kColorTolerance = 24;      // 忽略压缩/动画噪声
// 实心格判据：采样带切成 kCell 见方的格子，只有格子里绝大多数像素都变了才算「实心」。
// 为什么需要它：采样带下方常有终端/视频在持续刷新，逐像素 diff 会把它们一起算进来
// —— 实测在没有菜单的情况下整条带被算成 999x457 的「变化块」，菜单矩形直接失真。
// 菜单是**整块换色**（浅灰面板盖住深色终端）→ 格子实心；文字刷新是稀疏笔画 → 格子不实心。
static constexpr int kCell = 16;
static constexpr int kCellChangePct = 75;       // 格子内变化像素占比达到这个值才算实心格
static constexpr int kMinW = 220, kMinH = 200;  // 变化块最小尺寸（小于此多半是背后窗口在动）
static constexpr int kMaxLeft = 460;            // 变化块左边界最多到这里（菜单从左边区域展开）

SystemMenuWatcher::SystemMenuWatcher(QObject *parent) : QObject(parent) {
    // 首选通道：Cinnamon 自己的 D-Bus Eval（权威、精确、不受画面内容影响）
    m_probe = new CinnamonMenuProbe(this);
    connect(m_probe, &CinnamonMenuProbe::opened, this, [this](const QRect &r) {
        m_state = State::Open;
        m_lastMenuRect = r;
        emit menuOpened(r);
    });
    connect(m_probe, &CinnamonMenuProbe::closed, this, [this] {
        m_state = State::Closed;
        emit menuClosed();
    });

    m_dpy = XOpenDisplay(nullptr);
    if (!m_dpy) {
        qWarning() << "系统菜单联动：打不开 X 显示（非 X11 会话？像素兼底不可用）";
        emit unavailable(QStringLiteral("no X display"));
        return;
    }
    int ev = 0, err = 0;
    if (!XQueryExtension(m_dpy, "XInputExtension", &m_evBase, &ev, &err)) {
        qWarning() << "系统菜单联动：没有 XInput 扩展";
        emit unavailable(QStringLiteral("no XInput"));
        return;
    }
    int major = 2, minor = 1;
    if (XIQueryVersion(m_dpy, &major, &minor) != Success) {
        qWarning() << "系统菜单联动：XI2 协商失败";
        emit unavailable(QStringLiteral("XI2 negotiate failed"));
        return;
    }

    int n = 0;
    XIDeviceInfo *info = XIQueryDevice(m_dpy, XIAllDevices, &n);
    for (int i = 0; i < n; ++i) {
        if (info[i].use == XIMasterKeyboard && m_kbd < 0) m_kbd = info[i].deviceid;
        if (info[i].use == XIMasterPointer && m_ptr < 0) m_ptr = info[i].deviceid;
    }
    XIFreeDeviceInfo(info);
    if (m_kbd < 0 || m_ptr < 0) {
        qWarning() << "系统菜单联动：找不到主键盘/主指针";
        emit unavailable(QStringLiteral("no master devices"));
        return;
    }

    // 面板几何：_NET_WORKAREA 是每显示器 4 个数；有底部面板时 work.y+work.h < 屏幕高
    Screen *scr = DefaultScreenOfDisplay(m_dpy);
    const int screenH = HeightOfScreen(scr), screenW = WidthOfScreen(scr);
    Atom wa = XInternAtom(m_dpy, "_NET_WORKAREA", False);
    Atom type = None;
    int fmt = 0;
    unsigned long nitems = 0, after = 0;
    unsigned char *data = nullptr;
    m_panelTop = screenH;
    if (XGetWindowProperty(m_dpy, RootWindow(m_dpy, DefaultScreen(m_dpy)), wa, 0, 16, False,
                           XA_CARDINAL, &type, &fmt, &nitems, &after, &data) == Success && data) {
        const long *v = reinterpret_cast<long *>(data);
        for (unsigned long i = 0; i + 3 < nitems; i += 4) {
            const long bottom = v[i + 1] + v[i + 3];
            if (bottom < m_panelTop) m_panelTop = int(bottom);   // 最高那块工作区底边
        }
        XFree(data);
    }
    const int stripW = qMin(kStripW, screenW);
    const int stripH = qMin(kStripH, qMax(120, m_panelTop));
    m_stripRect = QRect(0, m_panelTop - stripH, stripW, stripH);
    qInfo().noquote() << QStringLiteral("系统菜单联动就绪 panelTop=%1 strip=%2x%3@%4,%5")
                             .arg(m_panelTop).arg(stripW).arg(kStripH).arg(m_stripRect.x())
                             .arg(m_stripRect.y());

    m_notifier = new QSocketNotifier(ConnectionNumber(m_dpy), QSocketNotifier::Read, this);
    connect(m_notifier, &QSocketNotifier::activated, this, [this] { pump(); });

    m_baselineTimer = new QTimer(this);
    m_baselineTimer->setInterval(500);      // 对账频率：500ms 足够快，开销约 5ms/tick
    connect(m_baselineTimer, &QTimer::timeout, this, &SystemMenuWatcher::tick);
}

SystemMenuWatcher::~SystemMenuWatcher() {
    stop();
    if (m_closedBase) XDestroyImage(m_closedBase);
    if (m_openBase) XDestroyImage(m_openBase);
    if (m_dpy) XCloseDisplay(m_dpy);
}

void SystemMenuWatcher::start() {
    if (!valid()) return;
    if (m_probe) m_probe->start(150);      // 150ms 轮询：菜单从任何入口打开都能检出

    // XI2 旁听照样装上：① 探针不可用时它就是唯一触发源；② 探针可用时 Super 按下能立即 ping，
    // 把“按下去→我们弹菜单”的延迟从 ≤150ms 压到 ≈一次 D-Bus 往返。
    if (m_dpy && m_kbd >= 0) {
        unsigned char mask[XIMaskLen(XI_LASTEVENT)];
        memset(mask, 0, sizeof(mask));
        XISetMask(mask, XI_RawKeyPress);
        XISetMask(mask, XI_RawKeyRelease);
        XIEventMask em;
        em.deviceid = m_kbd;
        em.mask_len = sizeof(mask);
        em.mask = mask;
        XISelectEvents(m_dpy, RootWindow(m_dpy, DefaultScreen(m_dpy)), &em, 1);

        unsigned char pmask[XIMaskLen(XI_LASTEVENT)];
        memset(pmask, 0, sizeof(pmask));
        XISetMask(pmask, XI_RawButtonPress);
        XISetMask(pmask, XI_RawButtonRelease);
        XIEventMask pem;
        pem.deviceid = m_ptr;
        pem.mask_len = sizeof(pmask);
        pem.mask = pmask;
        XISelectEvents(m_dpy, RootWindow(m_dpy, DefaultScreen(m_dpy)), &pem, 1);
        XSync(m_dpy, False);
    }

    // 400ms 宽限期：探针一直没回话就认为不是 Cinnamon，启用像素兼底
    QTimer::singleShot(400, this, [this] {
        if (m_probe && m_probe->available()) return;
        enablePixelFallback();
    });
    qInfo() << "系统菜单联动：开始监听（Cinnamon D-Bus 探针 + XInput2 触发）";
}

void SystemMenuWatcher::enablePixelFallback() {
    if (m_pixelMode || !m_dpy || m_stripRect.isEmpty()) return;
    m_pixelMode = true;
    refreshBaseline();
    if (m_baselineTimer && !m_baselineTimer->isActive()) m_baselineTimer->start();
    qInfo() << "系统菜单联动：Cinnamon 探针不可用（非 Cinnamon 桌面），改用采样带像素对账";
}

void SystemMenuWatcher::stop() {
    if (m_probe) m_probe->stop();
    if (m_baselineTimer) m_baselineTimer->stop();
    if (m_notifier) m_notifier->setEnabled(false);
}

void SystemMenuWatcher::pump() {
    if (!m_dpy) return;
    const KeyCode kSuperL = XKeysymToKeycode(m_dpy, XK_Super_L);
    const KeyCode kSuperR = XKeysymToKeycode(m_dpy, XK_Super_R);
    const KeyCode kEsc = XKeysymToKeycode(m_dpy, XK_Escape);
    XEvent xev;
    while (XPending(m_dpy)) {
        XNextEvent(m_dpy, &xev);
        if (xev.type != GenericEvent) continue;
        XGenericEventCookie *cc = &xev.xcookie;
        if (cc->extension != m_evBase || !XGetEventData(m_dpy, cc)) continue;
        switch (cc->evtype) {
        case XI_RawKeyRelease: {
            const XIRawEvent *r = static_cast<const XIRawEvent *>(cc->data);
            if (r->detail == kSuperL || r->detail == kSuperR) emit superReleased();
            else if (r->detail == kEsc) emit escapeReleased();
            break;
        }
        case XI_RawButtonPress: {
            const XIRawEvent *r = static_cast<const XIRawEvent *>(cc->data);
            if (r->detail != 4 && r->detail != 5) break;      // 4=滚轮上 5=滚轮下
            Window rr = None, cc2 = None;
            int rx = 0, ry = 0, wx = 0, wy = 0;
            unsigned int mods = 0;
            XQueryPointer(m_dpy, RootWindow(m_dpy, DefaultScreen(m_dpy)), &rr, &cc2, &rx, &ry,
                          &wx, &wy, &mods);
            emit rawWheel(QPoint(rx, ry), r->detail == 4 ? 1 : -1);
            break;
        }
        case XI_RawButtonRelease: {
            const XIRawEvent *r = static_cast<const XIRawEvent *>(cc->data);
            if (r->detail != 1) break;                 // 只关心左键
            Window rootRet = None, child = None;
            int rx = 0, ry = 0, wx = 0, wy = 0;
            unsigned int mods = 0;
            XQueryPointer(m_dpy, RootWindow(m_dpy, DefaultScreen(m_dpy)), &rootRet, &child,
                          &rx, &ry, &wx, &wy, &mods);
            emit rawClick(QPoint(rx, ry));
            // 光标是否在面板的"菜单按钮"区（面板最左边一块）—— 点它也算打开系统菜单
            if (wy >= m_panelTop && wx <= 140) {
                qInfo().noquote() << QStringLiteral("旁听到面板菜单按钮点击 at %1,%2").arg(wx).arg(wy);
                emit menuButtonClicked();
            }
            break;
        }
        default:
            break;
        }
        XFreeEventData(m_dpy, cc);
    }
}

bool SystemMenuWatcher::grabStrip(XImage **out) {
    *out = nullptr;
    if (!m_dpy) return false;
    Display *worker = m_dpy;   // 单线程用，直接用主连接
    XImage *img = XGetImage(worker, RootWindow(worker, DefaultScreen(worker)),
                            m_stripRect.x(), m_stripRect.y(), m_stripRect.width(),
                            m_stripRect.height(), AllPlanes, ZPixmap);
    if (!img) return false;
    *out = img;
    return true;
}

void SystemMenuWatcher::refreshBaseline() { tickNow(); }

bool SystemMenuWatcher::isMenuShape(const QRect &d) {
    // 判据（按实测 Cinnamon 菜单定的）：够大、从左边区域展开、落到底部面板上沿。
    // 背后的视频/终端窗口一般不会同时满足这三条。
    return d.isValid() && d.width() >= kMinW && d.height() >= kMinH
           && d.left() <= kMaxLeft && d.bottom() >= qMax(0, m_panelTop - 40);
}

void SystemMenuWatcher::tickNow() {
    // D-Bus 模式：直接问 Cinnamon，不做像素对账
    if (m_probe && m_probe->available()) {
        m_probe->ping();
        return;
    }
    if (!m_pixelMode) return;
    tick();
}

// 双基线对账：Closed 态下和"菜单关"的画面比；Open 态下和"菜单开"的画面比。
// 每次状态翻转都把当前画面固化成新基线，从而自动吸收桌面的其它变化（打字、视频）。
void SystemMenuWatcher::tick() {
    // Cinnamon 探针可用时，它才是权威，像素对账彻底不参与
    if (m_probe && m_probe->available()) return;
    if (!m_pixelMode) return;
    if (!m_dpy) return;
    XImage *cur = nullptr;
    if (!grabStrip(&cur)) return;

    if (!m_closedBase) {
        m_closedBase = cur;
        return;
    }
    if (m_paused && m_ignoreFromX < 0) {   // 既没排除列又不能污染 → 只能跳过这一轮
        XDestroyImage(cur);
        return;
    }

    if (m_state != State::Open) {
        const QRect d = diffRegion(m_closedBase, cur);
        if (isMenuShape(d)) {
            m_state = State::Open;
            m_lastMenuRect = d;
            if (m_openBase) XDestroyImage(m_openBase);
            m_openBase = cur;       // 固化"菜单开"的样子
            qInfo().noquote() << QStringLiteral("对账：系统菜单已打开 %1x%2@%3,%4")
                                     .arg(d.width()).arg(d.height()).arg(d.left()).arg(d.top());
            emit menuOpened(d);
            return;
        }
        if (m_baselineTimer && m_baselineTimer->isActive()) {
            // 没开：把当前画面吸收成基线（桌面本来就在变）
            XDestroyImage(m_closedBase);
            m_closedBase = cur;
            return;
        }
        XDestroyImage(cur);
        return;
    }

    // Open 态：与"菜单开"的那张比，变化大就是关上了（或换成了别的东西）
    if (!m_openBase) {
        m_state = State::Closed;
        XDestroyImage(cur);
        return;
    }
    const QRect d = diffRegion(m_openBase, cur);
    const bool changed = d.isValid() && d.width() >= 150 && d.height() >= 150;
    if (changed) {
        m_state = State::Closed;
        if (m_openBase) { XDestroyImage(m_openBase); m_openBase = nullptr; }
        XDestroyImage(m_closedBase);
        m_closedBase = cur;
        qInfo().noquote() << QStringLiteral("对账：系统菜单已关闭（变化 %1x%2@%3,%4）")
                                 .arg(d.width()).arg(d.height()).arg(d.left()).arg(d.top());
        emit menuClosed();
        return;
    }
    XDestroyImage(cur);
}

// 兼容旧接口
QRect SystemMenuWatcher::measureOpenMenu() {
    XImage *cur = nullptr;
    if (!grabStrip(&cur) || !m_closedBase) {
        if (cur) XDestroyImage(cur);
        return QRect();
    }
    const QRect d = diffRegion(m_closedBase, cur);
    XDestroyImage(cur);
    if (!isMenuShape(d)) {
        qInfo().noquote() << QStringLiteral("菜单像素验证不通过：变化块 %1x%2@%3,%4")
                                 .arg(d.width()).arg(d.height()).arg(d.left()).arg(d.top());
        return QRect();
    }
    return d;
}

bool SystemMenuWatcher::baselineLooksClean() { return m_state != State::Open; }



// 变化块 = 「实心格栅格」里最大的一块连通区域（含边界像素精确化）。
// 只取最大连通块而不是整条带的 min/max：终端刷新和菜单可能同时出现在带里，
// 用 min/max 会把两者合成一个巨大的假矩形（这正是改造前的问题）。
QRect SystemMenuWatcher::diffRegion(XImage *a, XImage *b) const {
    if (!a || !b) return QRect();
    const int w = qMin(a->width, b->width), h = qMin(a->height, b->height);
    if (w <= 0 || h <= 0) return QRect();

    const int gw = (w + kCell - 1) / kCell, gh = (h + kCell - 1) / kCell;
    QVector<quint8> solid(gw * gh, 0);
    for (int cy = 0; cy < gh; ++cy) {
        const int y0 = cy * kCell, y1 = qMin(h, y0 + kCell);
        for (int cx = 0; cx < gw; ++cx) {
            const int x0 = cx * kCell, x1 = qMin(w, x0 + kCell);
            // 排除"我们的菜单"所占的右侧列（否则它会一直被当成系统菜单的变化）
            if (m_ignoreFromX >= 0 && m_stripRect.left() + x1 > m_ignoreFromX) continue;
            int total = 0, changed = 0;
            for (int y = y0; y < y1; y += kStride) {
                for (int x = x0; x < x1; x += kStride) {
                    ++total;
                    const unsigned long ca = XGetPixel(a, x, y), cb = XGetPixel(b, x, y);
                    if (ca == cb) continue;
                    const int dr = int((ca >> 16) & 0xFF) - int((cb >> 16) & 0xFF);
                    const int dg = int((ca >> 8) & 0xFF) - int((cb >> 8) & 0xFF);
                    const int db = int(ca & 0xFF) - int(cb & 0xFF);
                    if (qAbs(dr) + qAbs(dg) + qAbs(db) > kColorTolerance) ++changed;
                }
            }
            if (total > 0 && changed * 100 >= total * kCellChangePct) solid[cy * gw + cx] = 1;
        }
    }

    // 最大连通块（4 邻接，BFS）。菜单是实心一大片，文字刷新是零散小点。
    QVector<quint8> seen(gw * gh, 0);
    QVector<int> stack;
    int bestCells = 0;
    QVector<int> bestCellsIdx;
    QVector<int> comp;
    for (int i = 0; i < gw * gh; ++i) {
        if (!solid[i] || seen[i]) continue;
        stack.clear();
        stack.append(i);
        seen[i] = 1;
        comp.clear();
        while (!stack.isEmpty()) {
            const int cur = stack.takeLast();
            comp.append(cur);
            const int cx = cur % gw, cy = cur / gw;
            const int nbr[4][2] = {{cx - 1, cy}, {cx + 1, cy}, {cx, cy - 1}, {cx, cy + 1}};
            for (auto &n : nbr) {
                if (n[0] < 0 || n[0] >= gw || n[1] < 0 || n[1] >= gh) continue;
                const int ni = n[1] * gw + n[0];
                if (!solid[ni] || seen[ni]) continue;
                seen[ni] = 1;
                stack.append(ni);
            }
        }
        if (comp.size() > bestCells) {
            bestCells = comp.size();
            bestCellsIdx = comp;
        }
    }
    if (bestCells == 0) return QRect();

    int minCx = gw, minCy = gh, maxCx = -1, maxCy = -1;
    for (int idx : bestCellsIdx) {
        const int cx = idx % gw, cy = idx / gw;
        minCx = qMin(minCx, cx);
        maxCx = qMax(maxCx, cx);
        minCy = qMin(minCy, cy);
        maxCy = qMax(maxCy, cy);
    }
    const int px = m_stripRect.left() + minCx * kCell;
    const int py = m_stripRect.top() + minCy * kCell;
    const int pw = qMin(m_stripRect.width() - minCx * kCell, (maxCx - minCx + 1) * kCell);
    const int ph = qMin(m_stripRect.height() - minCy * kCell, (maxCy - minCy + 1) * kCell);
    return QRect(px, py, pw, ph);
}

} // namespace ad
