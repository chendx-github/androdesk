#include "GuestWindow.h"
#include "LatencyStats.h"

#include <chrono>
#include <QHash>
#include <QVariant>

#include "Geometry.h"

#include <QSettings>
#include "ProfileStore.h"
#include <QMoveEvent>
#include <QScreen>
#include <climits>
#include "WmClass.h"
#include "Keys.h"

#include <QApplication>
#include <QBuffer>
#include <QClipboard>
#include <QCloseEvent>
#include <QCursor>
#include <QDateTime>
#include <QGuiApplication>
#include <QImage>
#include <QKeyEvent>
#include <QMimeData>
#include <QFontMetricsF>
#include <QMouseEvent>
#include <QNativeGestureEvent>
#include <QRandomGenerator>
#include <QPainterPath>
#include <QPropertyAnimation>
#include <QScreen>
#include <QWheelEvent>

#include <cmath>
#include <QTimer>
#include <QWindow>

namespace ad {

namespace wheel {
static bool s_natural = false;
bool natural() { return s_natural; }
void setNatural(bool on) { s_natural = on; }
}   // namespace wheel

using namespace chrome;

QString mouseModeLabel(MouseMode m) {
    switch (m) {
    case MouseMode::MouseSdk: return QStringLiteral("注入鼠标");
    case MouseMode::MouseUhid: return QStringLiteral("真鼠标(uhid)");
    default: return QStringLiteral("触摸");
    }
}

namespace {

// mouse-bind（抄 scrcpy 的策略层）：非左键到底"转发给设备"还是"当快捷键"。
// 右键例外：完全由 RightClick 决定（Back → 返回键；Passthrough → 转发），不看 Shift ——
// 用户要的是两个明确选项，Shift 再插一杠会让选项失效。
// 中键/侧键保持 scrcpy 的 bhsn + Shift 反转（注入鼠标档默认 bhsn，真鼠标档默认 ++++）。
enum class MouseBind { Click, Back, Home, AppSwitch, Notif };

MouseBind bindingFor(MouseMode mode, Qt::MouseButton b, bool shift, RightClick right) {
    if (b == Qt::RightButton)
        return right == RightClick::Passthrough ? MouseBind::Click : MouseBind::Back;
    if (b != Qt::MiddleButton && b != Qt::XButton1 && b != Qt::XButton2)
        return MouseBind::Click;          // 左键恒转发（scrcpy 同）
    MouseBind bound = MouseBind::Click;
    switch (b) {
    case Qt::MiddleButton: bound = MouseBind::Home; break;        // h
    case Qt::XButton1: bound = MouseBind::AppSwitch; break;       // s
    case Qt::XButton2: bound = MouseBind::Notif; break;           // n
    default: break;
    }
    // 注入鼠标/触摸：默认 bhsn、Shift 才转发；真鼠标：默认全转发（++++）、Shift 才 bhsn。
    const bool useBind = (mode != MouseMode::MouseUhid) != shift;
    return useBind ? bound : MouseBind::Click;
}

int keycodeForBind(MouseBind b) {
    switch (b) {
    case MouseBind::Back: return 4;        // KEYCODE_BACK
    case MouseBind::Home: return 3;        // KEYCODE_HOME
    case MouseBind::AppSwitch: return 187; // KEYCODE_APP_SWITCH
    default: return 0;
    }
}

}   // namespace

// 真实鼠标"按下立刻抬起"只有几毫秒，手机 App 会当噪声丢弃（源项目实测 60ms 才稳）
static constexpr qint64 kMinHoldMs = 60;
// MOVE 节流：60Hz 封顶，防把 guest 刷爆（源项目同款）
static constexpr qint64 kMoveThrottleMs = 16;

GuestWindow::GuestWindow(DeviceSession *session, int winId, const AppEntry &app, QObject *parent)
    : QWidget(nullptr), m_session(session), m_winId(winId), m_app(app) {
    Q_UNUSED(parent);
    const QByteArray sc = qgetenv("ANDRODESK_UI_SCALE");
    if (!sc.isEmpty()) {
        bool ok = false;
        const double v = sc.toDouble(&ok);
        if (ok && v > 0.2) m_ui.setScale(v);
    }

    // 无边框 + 透明：圆角与阴影画在自己的透明边距里（有合成器，Cinnamon 满足）
    setWindowFlags(Qt::Window | Qt::FramelessWindowHint);
    setAttribute(Qt::WA_TranslucentBackground, true);
    setAttribute(Qt::WA_OpaquePaintEvent, false);
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    // 让本机输入法（fcitx/ibus）把组字结果投过来，否则中文打不进 App
    setAttribute(Qt::WA_InputMethodEnabled, true);

    // 任务栏条目：标题=应用名，图标=Android 图标（这才叫"独立的任务栏图标"）
    setWindowTitle(m_app.label.isEmpty() ? m_app.pkg : m_app.label);
    if (session) {
        const QString suffix = m_app.userId == 0 ? QString()
                                                 : QStringLiteral(" (分身%1)").arg(m_app.userId);
        setWindowTitle(windowTitle() + suffix);
    }
    setObjectName(QStringLiteral("guest-%1-%2").arg(m_app.pkg).arg(m_app.userId));
    qApp->setProperty("androdeskWindow", true);
    // 剪贴板图片落盘的结果回来 → 在窗口里给一行反馈（否则用户完全不知道有没有发成功）
    if (m_session) {
        connect(m_session, &DeviceSession::imageSaved, this,
                [this](int id, const QString &path, int bytes) {
                    if (id != m_winId) return;
                    toastStatus(QStringLiteral("图片已入手机相册：%1（%2 KB）")
                                        .arg(path.section(QLatin1Char('/'), -2))
                                        .arg(bytes / 1024),
                                5000);
                });
    }
    // WM_CLASS 必须在**map 之前**写好：Cinnamon 的 WindowTracker 只在窗口被映射时（或首次见到它时）
    // 决定它属于哪个 Shell.App，之后再改属性不会重新分组（实测两个窗口仍然共用一个图标）。
    // 所以构造期就强制建原生窗口（WA_NativeWindow），把属性写进去，然后才 show()。
    setAttribute(Qt::WA_NativeWindow, true);
    // 只改窗口属性，**不动** QApplication::applicationName：
    // 曾经为了"让 Qt 创建时就写对 WM_CLASS"临时改全局 appName，副作用一堆
    // （QSettings 按 appName 分文件 → 配置读到别的文件里、日志/标题也跟着变），
    // 而且实测 Cinnamon 是按 pid/group 分组的，改了也没用。map 前写好属性就够。
    applyWmClass();

    // 出生尺寸按虚拟屏比例（稳态黑边 0）
    QScreen *scr = QGuiApplication::primaryScreen();
    const QSize avail = scr ? scr->availableGeometry().size() : QSize(1920, 1080);
    const double vdAspect = 720.0 / 1280.0;
    double h = std::min(avail.height() * 0.80, 1100.0);
    double w = h * vdAspect;
    if (w > avail.width() * 0.5) {
        w = avail.width() * 0.5;
        h = w / vdAspect;
    }
    const double m = m_ui.dp(shadowMargin);
    resize(int(w + 2 * m), int(h + 2 * m));
    const QPoint center = scr ? scr->availableGeometry().center() : QPoint(avail.width() / 2, avail.height() / 2);
    move(center.x() - int(w / 2) + int((m_winId % 6) * m_ui.dp(34.0)) - int(m_ui.dp(68.0)),
         center.y() - int(h / 2) + int((m_winId % 6) * m_ui.dp(34.0)) - int(m_ui.dp(68.0)));

    qInfo().noquote() << QStringLiteral("guest window 建窗 win=%1 pkg=%2 label=%3 size=%4x%5")
                             .arg(m_winId).arg(m_app.pkg, windowTitle())
                             .arg(width()).arg(height());
}

// WM_CLASS —— 决定 Cinnamon 任务栏怎么分组。
//
// Qt 只在**创建原生窗口时**按 QApplication::applicationName/desktopFileName 写一次 WM_CLASS，
// 所以单进程里所有窗口的 class 都一样 → 面板会把它们**归到同一个任务栏图标**下，
// 点开还要再挑窗口，谈不上"每个 App 独立的任务栏图标"。
//
// 这里在原生窗口刚建出来（winId() 迫使 create）、还没 map 的时候把 WM_CLASS 换成本窗口的
// 应用标识；WM 在 map 时读取属性，所以能生效。比"每个 App 起一个进程"省掉一整套
// 进程管理/端口分配/会话持久化。
void GuestWindow::showEvent(QShowEvent *e) {
    // 第一次显示时把 WM_CLASS 换成本窗口的标识（必须在 map 之前/或立刻触发重新分组）
    if (!m_wmClassApplied) {
        m_wmClassApplied = true;
        applyWmClass();
    qInfo().noquote() << QStringLiteral("WM_CLASS=%1 win=%2").arg(wmClassId()).arg(m_winId);
    }
    QWidget::showEvent(e);
}

QString GuestWindow::wmClassId() const {
    QString id = QStringLiteral("androdesk-%1").arg(m_app.pkg);
    if (m_app.userId != 0) id += QStringLiteral("@%1").arg(m_app.userId);   // 分身用独立图标
    return id;
}

void GuestWindow::applyWmClass() {
    // 注意：这里只能用 windowHandle()->winId()。Qt6 里 QWidget::winId() 在 show() 之后
    // 仍可能返回占位值 1（实测），拿它去 XChangeProperty 会 BadWindow 而静默失败。
    const WId wid = windowHandle() ? windowHandle()->winId() : 0;
    if (!wid) {
        qWarning() << "WM_CLASS：没有原生窗口句柄，任务栏会按同一类分组";
        return;
    }
    setWmClass(wid, wmClassId());
}

QRectF GuestWindow::visibleRect() const {
    const bool decorated = !(windowState() & (Qt::WindowMaximized | Qt::WindowFullScreen));
    const double m = decorated ? m_ui.dp(shadowMargin) : 0.0;
    return ad::visibleRect(QRectF(QPointF(0, 0), QSizeF(size())), m);
}

double GuestWindow::titleBarHeight() const {
    // 只有**真全屏**才不画标题栏（那时确实不该露一条亮线）。
    // 最大化时仍然画：否则三键消失，用户就没有"还原"的入口了（点标题栏双击也没有标题栏）。
    if (windowState() & Qt::WindowFullScreen) return 0.0;
    return m_ui.dp(chrome::titleH);
}

// 顶部要裁多少像素。规则：
//  · 只有 rot==0 才裁（横屏时“顶部”对应缓冲区的另一条边，宁可不动，也不要把内容裁斜）；
//  · 值来自设备侧（随 OK open 报回来的 status_bar_height，已按该屏 dpi 换算）；
//  · 上限 = 帧高一半，防设备报错值把画面裁没；
//  · 环境变量 ANDRODESK_CROP_STATUSBAR=0 可一键关掉（回退到“保留空白”的老观感）。
// 顶部要不要裁掉（默认**不裁**）。
// 为什么默认关：用户明确要求“不要裁剪”（裁掉的是 App 自己的画面内容，
// 保留完整画面比省那一条像素重要）。需要省位的人可以显式开：
//   ANDRODESK_CROP_STATUSBAR=1     按设备上报的状态栏高度裁
//   ANDRODESK_CROP_PX=<n>          直接指定裁多少个帧像素（自动开启）
// 另外：横屏（rot&1）永远不裁 —— 那时“顶部”对应缓冲区另一条边，裁了会把内容裁斜。
int GuestWindow::cropTopPx() const {
    if (m_frame.isNull()) return 0;
    const QByteArray pxEnv = qgetenv("ANDRODESK_CROP_PX");
    if (!pxEnv.isEmpty()) {
        bool ok = false;
        const int v = pxEnv.toInt(&ok);
        if (ok) return qBound(0, v, qMax(0, m_frame.height() / 2));
    }
    const QByteArray env = qgetenv("ANDRODESK_CROP_STATUSBAR");
    if (env.isEmpty() || env == "0") return 0;      // 默认：不裁
    if (m_rot & 1) return 0;
    if (!m_session) return 0;
    return qBound(0, m_session->statusBarPx(m_winId), qMax(0, m_frame.height() / 2));
}

// 窗口坐标 → guest 逻辑坐标（已把裁切补回去，保证“看到的就是点到的”）
QPointF GuestWindow::toGuestPoint(const QPointF &local) const {
    if (m_frame.isNull() || m_frame.width() <= 0) return QPointF(-1, -1);
    const int crop = qMin(cropTopPx(), qMax(0, m_frame.height() - 2));
    const int srcH = qMax(1, m_frame.height() - crop);
    const QPointF gp = slotToGuest(contentSlot(), m_rot, m_frame.width(), srcH, m_cover, local);
    if (gp.x() < 0) return gp;                       // 黑边里：保持 -1 语义
    return QPointF(gp.x(), gp.y() + crop);           // 补回被裁掉的顶部才是真 VD 坐标
}

QRectF GuestWindow::contentSlot() const {
    const QRectF vis = visibleRect();
    const double t = titleBarHeight();
    if (t <= 0) return ad::contentSlot(vis);
    return QRectF(vis.left() + 1, vis.top() + t, vis.width() - 2, vis.height() - t - 1);
}

QSize GuestWindow::contentPixelSize() const {
    const QRectF slot = contentSlot();
    return QSize(int(slot.width()), int(slot.height()));
}

double GuestWindow::measuredZoomPercent() const {
    const int fw = m_frame.width();
    if (fw <= 0) return 100.0;
    // 用"可见区域宽"而不是 contentSlot（后者内缩了 1px 边框），否则 470→468 会显示成 99%，
    // 看着像"选了 100% 却没到 100%"。
    return 100.0 * visibleRect().width() / double(fw);
}

// 面板/日志看到的"缩放比例"必须是用户设定的那个值；只有还没定过（0）时才回落到实测。
double GuestWindow::zoomPercent() const {
    return m_zoomPct > 0 ? m_zoomPct : measuredZoomPercent();
}

void GuestWindow::setZoomPct(double pct) {
    // 存百分数（25..400），与面板/档案同一单位；内部算几何时才 /100
    const double p = qBound(25.0, pct, 400.0);
    if (qFuzzyCompare(p, m_zoomPct)) return;
    m_zoomPct = p;
    qInfo().noquote() << QStringLiteral("guest 缩放设定 win=%1 → %2%")
                             .arg(m_winId).arg(p, 0, 'f', 0);
}

void GuestWindow::setRotation(int rot) {
    rot = ((rot % 4) + 4) % 4;
    if (rot == m_displayRot) return;

    // ---- 防震荡闸门（兜底，不是主修）
    // 主修在下面对 m_skipGeomOnce 的处理：旋转不再触发"改虚拟屏分辨率"，循环的成因就没了。
    // 但仍有 App 会自己来回请求横竖屏（源项目实测抖音 1 秒抖一轮），那种情况要能自愈：
    // 2 秒内抖到 4 次就冻结 1.5 秒，只认第一次，期间的变化丢掉（有日志可查）。
    const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
    if (nowMs < m_rotGuardUntilMs) {
        qInfo().noquote() << QStringLiteral("guest 旋转 win=%1 抖动期间丢弃 rot=%2（冻结剩余 %3ms）")
                                 .arg(m_winId).arg(rot).arg(m_rotGuardUntilMs - nowMs);
        return;
    }
    if (nowMs - m_rotFirstFlipMs > 2000) {
        m_rotFirstFlipMs = nowMs;
        m_rotFlips = 0;
    }
    if (++m_rotFlips >= 4) {
        m_rotGuardUntilMs = nowMs + 1500;
        m_rotFlips = 0;
        qInfo().noquote() << QStringLiteral("guest 旋转 win=%1 2 秒内抖了 4 次 → 冻结 1.5s")
                                 .arg(m_winId);
    }

    const bool wasOdd = (m_displayRot & 1) == 1, nowOdd = (rot & 1) == 1;
    m_displayRot = rot;
    // 纹理**必须真的转**：设备侧只让平台把显示内容转 90°（Screen.startRotationWatch 明确
    // 不对调 VD 宽高），所以编码出来的仍是 W×H 的 buffer，里面是横过来的内容。
    // 以前这里写死 m_rot=0 并假设"设备侧会对调宽高"（那条注释是错的），结果画面被压扁，
    // 而且下面那次窗口互换会把横过来的槽位喂给 Shell 去改 VD 分辨率 —— 见下。
    // 方向取 `-rot`：实测 Display.getRotation()=1 时把纹理顺时针旋转 90° 会整体颠到 180°
    // （用户直接看到"屏幕是反的"，截图里状态栏时间 16:02 呈 20:91），要用逆时针。
    m_rot = (4 - rot) % 4;
    qInfo().noquote() << QStringLiteral("guest 旋转 win=%1 → %2（纹理旋转=%3，长宽互换=%4）")
                             .arg(m_winId).arg(rot).arg(m_rot).arg(nowOdd != wasOdd ? 1 : 0);
    if (nowOdd != wasOdd) {
        // 内容长宽翻转了：窗口跟着互换（保持面积），否则会白边一片
        const bool maxed = windowState() & (Qt::WindowMaximized | Qt::WindowFullScreen);
        if (!maxed) {
            const QRect g = geometry();
            const QPoint c = g.center();
            const int nw = g.height(), nh = g.width();
            if (nw != g.width() || nh != g.height()) {
                // ★ 这次 resize 是**旋转造成的，不是用户拖窗口**：必须丢掉随之而来的那一次
                //   contentGeometryChanged，否则 Shell::resizeVdToSlot 会拿横过来的槽位去
                //   RESIZE 虚拟屏 → 平台把 rotation 重置回 0 → 窗口再换回 → RESIZE 回竖屏
                //   → App 又请求横屏 …… 无限循环（实测微信每 1~2 秒一轮，每轮还重建一次解码器）。
                //   旋转期间几何必须冻结：VD 尺寸只跟用户拖窗口/改档案有关。
                m_skipGeomOnce = true;
                setGeometry(QRect(c.x() - nw / 2, c.y() - nh / 2, nw, nh));
            }
        }
    }
    update();
}

void GuestWindow::sizeWindowForZoom(double pct, int vdW, int vdH) {
    const int fw = vdW > 0 ? vdW : m_frame.width();
    const int fh = vdH > 0 ? vdH : m_frame.height();
    if (fw <= 0 || fh <= 0) {
        qWarning() << "缩放：还没有虚拟屏尺寸，先等首帧或从档案里带";
        return;
    }
    const double z = qBound(0.2, pct / 100.0, 3.0);
    const double m = m_ui.dp(chrome::shadowMargin);
    const double th = titleBarHeight();
    QScreen *scr = QGuiApplication::primaryScreen();
    const QRect avail = scr ? scr->availableGeometry() : QRect(0, 0, 1920, 1080);
    int cw = int(std::lround(fw * z));
    int ch = int(std::lround(fh * z));
    // 别把窗口撑出可用区（超了就等比压回来，宁可百分比和实际略有偏差）
    const int maxW = int(avail.width() - 2 * m);
    const int maxH = int(avail.height() - 2 * m - th);
    if (cw > maxW || ch > maxH) {
        const double k = std::min(double(maxW) / cw, double(maxH) / ch);
        cw = int(cw * k);
        ch = int(ch * k);
        qInfo().noquote() << QStringLiteral("缩放：窗口超出可用区，等比压到 %1x%2")
                                 .arg(cw).arg(ch);
    }
    const QPoint keep = pos();
    m_skipGeomOnce = true;            // 本次 resize 是缩放引起的，不要再去改虚拟屏分辨率
    resize(int(cw + 2 * m), int(ch + 2 * m + th));
    move(keep);
    // 承认夹取：请求 100% 但窗口装不下时，实际比例会小一些 —— 日志要写实际值，
    // 否则"选了 100% 面板却显示 76%"会让人以为没生效。
    const double eff = 100.0 * cw / double(fw);
    // 记"实际生效"的百分比：窗口被可用区夹过之后，真实比例就是 eff，
    // 记请求值会让后续 VD=槽位/缩放 算错（76% 记成 100% → 分辨率少算 1/4）。
    m_zoomPct = eff;
    qInfo().noquote() << QStringLiteral("guest 缩放 win=%1 请求 %2% → 实际 %3%（VD %4x%5 → 内容 %6x%7，窗口 %8x%9）")
                             .arg(m_winId).arg(pct, 0, 'f', 0).arg(eff, 0, 'f', 0)
                             .arg(fw).arg(fh).arg(cw).arg(ch).arg(width()).arg(height());
    update();
}

void GuestWindow::setKeyUhid(bool on) {
    if (m_keyUhid == on) return;
    m_keyUhid = on;
    if (m_session && m_winId >= 0) m_session->setKeyMode(m_winId, on);
    qInfo().noquote() << QStringLiteral("guest 键盘模式 win=%1 %2")
                                 .arg(m_winId).arg(on ? QStringLiteral("真键盘(uhid)")
                                                      : QStringLiteral("注入"));
}

void GuestWindow::setRightClick(RightClick m) {
    if (m_rightClick == m) return;
    m_rightClick = m;
    // 不影响设备侧状态（绑定在鼠标按下时现算），所以只改本地值 + 打日志供冒烟/复验 grep
    qInfo().noquote() << QStringLiteral("guest 右键行为 win=%1 %2")
                             .arg(m_winId)
                             .arg(m == RightClick::Passthrough ? QStringLiteral("穿透")
                                                               : QStringLiteral("返回"));
}

void GuestWindow::setMouseMode(MouseMode m) {
    if (m_mouseMode == m) return;
    // 从真鼠标档切走：先把光标还回去。否则鼠标还被 grab、光标还是空的，用户会以为窗口卡死。
    if (m_mouseMode == MouseMode::MouseUhid) endRelativeCapture("mode");
    m_mouseMode = m;
    m_buttons = 0;
    m_bindKey[0] = m_bindKey[1] = m_bindKey[2] = m_bindKey[3] = m_bindKey[4] = 0;
    // 设备侧也要知道：真鼠标档要建 UHID 鼠标设备，切回触摸要拆掉。
    if (m_session && m_winId >= 0) m_session->setMouseMode(m_winId, int(m));
    qInfo().noquote() << QStringLiteral("guest 鼠标模式 win=%1 %2")
                             .arg(m_winId).arg(mouseModeLabel(m));
}

void GuestWindow::setCover(bool on) {
    if (m_cover == on) return;
    m_cover = on;
    qInfo().noquote() << QStringLiteral("guest 显示模式 win=%1 cover=%2")
                             .arg(m_winId).arg(on ? 1 : 0);
    update();
}

void GuestWindow::setStrictRes(bool on) {
    if (m_strictRes == on) return;
    m_strictRes = on;
    qInfo().noquote() << QStringLiteral("guest 锁定分辨率 win=%1 strict=%2")
                             .arg(m_winId).arg(on ? 1 : 0);
    update();
}

void GuestWindow::toggleMaximize() {
    if (windowState() & Qt::WindowMaximized) showNormal();
    else showMaximized();
    qInfo().noquote() << QStringLiteral("guest %1 win=%2")
                             .arg((windowState() & Qt::WindowMaximized) ? "最大化" : "还原")
                             .arg(m_winId);
    update();
}

void GuestWindow::minimizeWindow() {
    qInfo().noquote() << QStringLiteral("guest 最小化 win=%1").arg(m_winId);
    setWindowState(windowState() | Qt::WindowMinimized);
}

bool GuestWindow::inputReady() const {
    return m_remoteReady && !m_frame.isNull() && !m_suspended;
}

void GuestWindow::setRemoteReady(bool ready) {
    m_remoteReady = ready;
    if (!ready) m_status = QStringLiteral("虚拟屏已释放");
    update();
}

void GuestWindow::suspendRemote() {
    if (m_suspended) return;
    m_suspended = true;
    if (m_relative) endRelativeCapture("suspend");   // 挂起时千万别攥着指针
    if (m_session && m_winId >= 0) m_session->suspendWindow(m_winId);
    qInfo().noquote() << QStringLiteral("guest 挂起 win=%1 pkg=%2（进程与虚拟屏都保留）")
                             .arg(m_winId).arg(m_app.pkg);
    hide();
    emit windowClosed(this);
}

void GuestWindow::resumeRemote() {
    if (!m_suspended) return;
    m_suspended = false;
    if (m_session && m_winId >= 0) m_session->resumeWindow(m_winId);
    show();
    raise();
    activateWindow();
    qInfo().noquote() << QStringLiteral("guest 恢复 win=%1 pkg=%2 帧=%3")
                             .arg(m_winId).arg(m_app.pkg).arg(m_frame.isNull() ? 0 : 1);
    update();
}

void GuestWindow::refreshWmClass() {
    applyWmClass();
    qInfo().noquote() << QStringLiteral("刷新 WM_CLASS（触发任务栏重新解析 App）win=%1 class=%2")
                             .arg(m_winId).arg(wmClassId());
}

void GuestWindow::setAppIcon(const QIcon &icon) {
    if (icon.isNull()) return;
    m_icon = icon;
    setWindowIcon(icon);
    update();
    qInfo().noquote() << QStringLiteral("guest 窗口图标已设 win=%1 sizes=%2")
                             .arg(m_winId).arg(icon.availableSizes().size());
}

void GuestWindow::onFrameReady() {
    if (!m_session || m_winId < 0) return;
    m_frame = m_session->frame(m_winId);
    m_frameArrivalNs = m_session->frameArrivalNs(m_winId);
    m_frameWireMs = m_session->frameWireMs(m_winId);
    if (m_frame.isNull()) return;
    if (!m_remoteReady) {
        m_remoteReady = true;
        qInfo().noquote() << QStringLiteral("guest 首帧 win=%1 %2x%3 pkg=%4")
                                 .arg(m_winId).arg(m_frame.width()).arg(m_frame.height())
                                 .arg(m_app.pkg);
    }
    m_status.clear();
    update();
}

void GuestWindow::applyWindowStateUi() {
    const bool decorated = !(windowState() & (Qt::WindowMaximized | Qt::WindowFullScreen));
    if (decorated) setAttribute(Qt::WA_TranslucentBackground, true);
    update();
}

void GuestWindow::resizeEvent(QResizeEvent *e) {
    QWidget::resizeEvent(e);
    applyWindowStateUi();
    saveGeometrySoon();
    // 窗口尺寸变了（用户拖边框/最大化）：缩放比例不动，按 槽位/缩放 重算虚拟屏分辨率。
    // 但**缩放自己引发的 resize 不能走这条**（原始语义：缩放只改窗口大小，分辨率一个字不动），
    // 所以先丢掉一次。
    // 去抖 150ms：拖动过程中每帧都重建编码器既卡又浪费。
    if (!m_geomTimer) {
        m_geomTimer = new QTimer(this);
        m_geomTimer->setSingleShot(true);
        m_geomTimer->setInterval(150);
        connect(m_geomTimer, &QTimer::timeout, this, [this] {
            if (m_skipGeomOnce) {          // 这次是缩放造成的，忽略
                m_skipGeomOnce = false;
                return;
            }
            if (!m_suspended) emit contentGeometryChanged(this);
        });
    }
    m_geomTimer->start();
}

void GuestWindow::paintEvent(QPaintEvent *) {
    // 分段计时：paint 自身耗时 + 帧到达→绘制完成（含事件循环/合成等待）+ 设备编码→绘制完成
    const auto t0 = std::chrono::steady_clock::now();
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::SmoothPixmapTransform, true);

    const bool decorated = !(windowState() & (Qt::WindowMaximized | Qt::WindowFullScreen));
    const QRectF vis = visibleRect();
    const double r = decorated ? m_ui.dp(radius) : 0.0;

    if (decorated) ui_softShadowLocal(p, vis, r);

    QPainterPath clip;
    if (decorated) clip.addRoundedRect(vis, r, r);
    else clip.addRect(vis);
    p.save();
    p.setClipPath(clip);
    ui_vGradientLocal(p, vis);

    const QRectF slot = contentSlot();
    if (!m_frame.isNull() && m_frame.width() > 0) {
        // 顶部裁切：把设备侧报回来的状态栏高度从画面里去掉（见 cropTopPx）。
        // 做法上只要把“可用逻辑高度”减掉 crop、并把源矩形从 y=crop 开始，
        // texGeom 就会自动按新高度重算缩放 → 内容不仅不留白，还会变得更大。
        const int crop = qMin(cropTopPx(), qMax(0, m_frame.height() - 2));
        const int srcH = qMax(1, m_frame.height() - crop);
        double g[5];
        texGeom(slot, m_rot, m_frame.width(), srcH, m_cover, g);
        const double s = g[0];
        const double dw = s * g[3];          // 最终占位（已按旋转后的逻辑宽高算）
        const double dh = s * g[4];
        const bool odd = (m_rot & 1) == 1;   // 90°/270°：纹理要转 90°
        const QRectF visBox(slot.center().x() - dw / 2, slot.center().y() - dh / 2, dw, dh);
        if (m_rot != m_loggedRot) {
            m_loggedRot = m_rot;
            qInfo().noquote()
                << QStringLiteral("旋转绘制 win=%1 rot=%2 frame=%3x%4 slot=%5x%6 scale=%7 占位=%8x%9")
                       .arg(m_winId).arg(m_rot).arg(m_frame.width()).arg(m_frame.height())
                       .arg(int(slot.width())).arg(int(slot.height())).arg(s, 0, 'f', 3)
                       .arg(int(dw)).arg(int(dh));
            // 自检：绘制（p.rotate(90*rot)）与命中（slotToGuest）必须互逆。
            // 历史上 rot=3 用了 rot=1 的公式，横屏点击整片歪掉却只能靠用户发现；
            // 这里在每次旋转/换帧后跑一次四点往返，误差 >1px 就直接告警。
            const double err = ad::geometryRoundTripErrorPx(slot, m_rot, m_frame.width(), srcH,
                                                           m_cover);
            if (err > 1.0)
                qWarning().noquote()
                    << QStringLiteral("几何自检失败：绘制与触摸映射不互逆 win=%1 rot=%2 误差=%3px")
                           .arg(m_winId).arg(m_rot).arg(err, 0, 'f', 2);
            else
                qInfo().noquote()
                    << QStringLiteral("几何自检 ok win=%1 rot=%2 往返误差=%3px")
                           .arg(m_winId).arg(m_rot).arg(err, 0, 'f', 2);
        }
        // 旋转用 painter 变换做，不拷贝纹理（每帧拷一张 1080p 图太贵）。
        // 旋转后坐标系里的绘制框要把宽高换回来，画出来才是 dw×dh。
        p.save();
        p.translate(slot.center());
        if (m_rot) p.rotate(90.0 * m_rot);
        // 源矩形裁掉顶部 crop（旋转时只对 rot==0 裁，cropTopPx() 已经返回 0）
        p.drawImage(QRectF(odd ? -dh / 2 : -dw / 2, odd ? -dw / 2 : -dh / 2, odd ? dh : dw,
                           odd ? dw : dh),
                    m_frame, QRectF(0, crop, m_frame.width(), srcH));
        p.restore();
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(QColor(0, 0, 0, 0x33), std::max(1.0, m_ui.dp(0.8))));
        p.drawRect(visBox.adjusted(0, 0, -1, -1));
    } else {
        paintPlaceholder(p, vis);
    }
    paintTitleBar(p, vis);
    p.restore();

    // 1 物理像素边框：全屏不画（画了会在贴边画面外露一条亮线）
    if (decorated) {
        const bool focus = isActiveWindow();
        p.setBrush(Qt::NoBrush);
        p.setPen(QPen(QColor(255, 255, 255, focus ? 0x55 : 0x26), borderWidth));
        p.drawRoundedRect(vis, r, r);
    }

    paintHandle(p, vis);

    if (ad::st().enabled()) {
        const auto t1 = std::chrono::steady_clock::now();
        const qint64 nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 t1.time_since_epoch()).count();
        const double paintMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
        ad::st().add(ad::Stage::Paint, paintMs);
        if (m_frameArrivalNs > 0) {
            const double ageMs = double(nowNs - m_frameArrivalNs) / 1e6;
            ad::st().add(ad::Stage::FrameAge, ageMs);
            if (m_frameWireMs >= 0) ad::st().add(ad::Stage::Total, ageMs + m_frameWireMs);
        }
        ad::st().tick();
    }
}

void GuestWindow::ui_softShadowLocal(QPainter &p, const QRectF &vis, double r) const {
    m_ui.softShadow(p, vis, r, shadowSpread, shadowDy, shadowAlpha);
}

void GuestWindow::ui_vGradientLocal(QPainter &p, const QRectF &vis) const {
    m_ui.vGradient(p, vis, QColor(0x1E, 0x1E, 0x24), QColor(0x12, 0x12, 0x15));
}

// 占位态：等首帧 / 失败原因
void GuestWindow::paintPlaceholder(QPainter &p, const QRectF &vis) {
    const QPointF c = vis.center();
    const QString app = m_app.label.isEmpty() ? m_app.pkg : m_app.label;
    m_ui.label(p, app, c.x(), c.y() - m_ui.dp(4.0), 13.0, QColor(255, 255, 255, 0xD8), true,
               Qt::AlignHCenter);
    const QString sub = m_status.isEmpty() ? QStringLiteral("等首帧…") : m_status;
    m_ui.mono(p, sub, c.x(), c.y() + m_ui.dp(16.0), 9.5, QColor(255, 255, 255, 0x77),
              Qt::AlignHCenter);
    m_ui.mono(p, QStringLiteral("%1%2").arg(m_app.pkg, m_app.userId ? QStringLiteral(" u%1").arg(m_app.userId) : QString()),
              c.x(), c.y() + m_ui.dp(34.0), 9.0, QColor(255, 255, 255, 0x44), Qt::AlignHCenter);
}

// 三键命中矩形：绘制与命中测试共用一套几何（源项目的教训：两套算法一定会校不准）
void GuestWindow::relayoutTitleBar(const QRectF &vis) {
    m_titleBar = m_btnMin = m_btnMax = m_btnClose = QRectF();
    const double th = titleBarHeight();
    if (th <= 0) return;
    m_titleBar = QRectF(vis.left(), vis.top(), vis.width(), th);
    const double bw = std::min(m_ui.dp(chrome::titleBtnW), vis.width() / 5.0);
    m_btnClose = QRectF(m_titleBar.right() - bw, m_titleBar.top(), bw, th);
    m_btnMax = m_btnClose.translated(-bw, 0);
    m_btnMin = m_btnMax.translated(-bw, 0);
}

void GuestWindow::paintTitleBar(QPainter &p, const QRectF &vis) {
    relayoutTitleBar(vis);
    if (m_titleBar.isEmpty()) return;
    const bool active = isActiveWindow();
    // 半透明黑压一条：既压住画面又不破坏圆角（在 clip 里画，天然被裁）
    p.fillRect(m_titleBar, QColor(0, 0, 0, active ? 0x73 : 0x54));
    p.setPen(QPen(QColor(255, 255, 255, 0x1A), 1));
    p.drawLine(QPointF(m_titleBar.left(), m_titleBar.bottom() - 0.5),
               QPointF(m_titleBar.right(), m_titleBar.bottom() - 0.5));

    // 左：应用图标 + 标题（放不下就省略号）
    const double icon = m_ui.dp(chrome::titleIcon);
    double x = m_titleBar.left() + m_ui.dp(8);
    if (!m_icon.isNull()) {
        m_icon.paint(&p, QRect(int(x), int(m_titleBar.center().y() - icon / 2), int(icon),
                               int(icon)));
        x += icon + m_ui.dp(7);
    }
    const double availW = m_btnMin.left() - m_ui.dp(6) - x;
    if (availW > m_ui.dp(24)) {
        QFont f = m_ui.font(9.5, true);
        p.setFont(f);
        QFontMetricsF fm(f);
        p.setPen(QColor(255, 255, 255, active ? 0xE6 : 0xB3));
        p.drawText(QRectF(x, m_titleBar.top(), availW, m_titleBar.height()),
                   Qt::AlignLeft | Qt::AlignVCenter,
                   fm.elidedText(windowTitle(), Qt::ElideRight, availW));
    }

    // 右：− □ ✕（悬停才有底色；关闭键红色）
    auto bg = [&](const QRectF &r, bool hover, bool danger) {
        if (!hover) return;
        p.fillRect(r, danger ? QColor(0xE8, 0x11, 0x23, 0xD9) : QColor(255, 255, 255, 0x1F));
    };
    bg(m_btnMin, m_hoverMin, false);
    bg(m_btnMax, m_hoverMax, false);
    bg(m_btnClose, m_hoverClose, true);
    const QColor fg(255, 255, 255, active ? 0xE6 : 0xB3);
    const double lw = std::max(1.4, m_ui.dp(1.1));
    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(fg, lw));

    // −
    {
        const QPointF c = m_btnMin.center();
        const double h = m_ui.dp(4.5);
        p.drawLine(QPointF(c.x() - h, c.y()), QPointF(c.x() + h, c.y()));
    }
    // □ / ⧉（最大化后画"还原"的双框）
    {
        const QPointF c = m_btnMax.center();
        const double h = m_ui.dp(4.0);
        if (windowState() & Qt::WindowMaximized) {
            p.drawRect(QRectF(c.x() - h, c.y() - h + m_ui.dp(1.2), h * 2 - m_ui.dp(1.2),
                              h * 2 - m_ui.dp(1.2)));
            p.setPen(QPen(fg, std::max(1.0, lw * 0.8)));
            p.drawLine(QPointF(c.x() - h + m_ui.dp(1.2), c.y() - h),
                       QPointF(c.x() - h + m_ui.dp(1.2), c.y() - h + m_ui.dp(1.0)));
            p.drawLine(QPointF(c.x() - h + m_ui.dp(1.2), c.y() - h),
                       QPointF(c.x() + h, c.y() - h));
        } else {
            p.drawRect(QRectF(c.x() - h, c.y() - h, h * 2, h * 2));
        }
    }
    // ✕
    {
        const QPointF c = m_btnClose.center();
        const double h = m_ui.dp(4.2);
        p.drawLine(QPointF(c.x() - h, c.y() - h), QPointF(c.x() + h, c.y() + h));
        p.drawLine(QPointF(c.x() - h, c.y() + h), QPointF(c.x() + h, c.y() - h));
    }
}

QRectF GuestWindow::handleRect() const {
    // 现算，不缓存：早期版本只在 paint 里写 m_handle，窗口刚显示/刚改过尺寸时命中矩形
    // 还是旧的，点箭头会落到别的分支（实测就是"点箭头变成了拖/缩放"）。
    const QRectF vis = visibleRect();
    const double w = std::min(m_ui.dp(handleW), vis.width() * 0.4);
    const double h = std::min(m_ui.dp(handleH), std::max(vis.height() * 0.1, m_ui.dp(handleH) * 0.5));
    return QRectF(vis.center().x() - w / 2, vis.top(), w, std::min(h, titleBarHeight() > 0
                                                                  ? titleBarHeight() : h));
}

void GuestWindow::paintHandle(QPainter &p, const QRectF &vis) {
    m_handle = handleRect();
    if (m_handle.width() <= 0) return;
    const double cx = m_handle.center().x();
    const double cy = m_handle.center().y();
    const double aw = m_ui.dp(5.5);
    const QRectF pill(cx - m_ui.dp(17.0), m_handle.top() + m_ui.dp(1.0), m_ui.dp(34.0),
                      m_handle.height() - m_ui.dp(3.0));
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(0, 0, 0, isActiveWindow() ? 0x4D : 0x33));
    p.drawRoundedRect(pill, pill.height() / 2, pill.height() / 2);
    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(QColor(255, 255, 255, isActiveWindow() ? 0xE6 : 0x99),
                  std::max(1.4, m_ui.dp(1.1))));
    p.drawLine(QPointF(cx - aw, cy - aw * 0.55), QPointF(cx, cy + aw * 0.55));
    p.drawLine(QPointF(cx, cy + aw * 0.55), QPointF(cx + aw, cy - aw * 0.55));
}

GuestWindow::Edge GuestWindow::edgeAt(const QPointF &pt) const {
    if (windowState() & (Qt::WindowMaximized | Qt::WindowFullScreen)) return Edge::None;
    const QRectF vis = visibleRect();
    if (!rect().contains(pt.toPoint())) return Edge::None;
    // ★ 缩放热区一律放在**可见矩形之外**的透明阴影留白里（16dp），可见区域里每一个像素都归 App。
    //   以前左右/下边是往可见区内缩 10dp（pt.x() <= vis.left() + e），等于把 App 贴边的
    //   10dp 点击/拖拽抢走了 —— 列表滚动条、贴边按钮、从边缘开始的拖动选择全都点不动。
    //   顶边本来就是这么做的（pt.y() < vis.top()），现在四边统一。
    const bool l = pt.x() < vis.left();
    const bool rr = pt.x() > vis.right();
    const bool t = pt.y() < vis.top();
    const bool b = pt.y() > vis.bottom();
    if (t && l) return Edge::TL;
    if (t && rr) return Edge::TR;
    if (b && l) return Edge::BL;
    if (b && rr) return Edge::BR;
    if (l) return Edge::Left;
    if (rr) return Edge::Right;
    if (t) return Edge::Top;
    if (b) return Edge::Bottom;
    return Edge::None;
}

Qt::CursorShape GuestWindow::cursorFor(Edge e) {
    switch (e) {
    case Edge::Left: case Edge::Right: return Qt::SizeHorCursor;
    case Edge::Top: case Edge::Bottom: return Qt::SizeVerCursor;
    case Edge::TL: case Edge::BR: return Qt::SizeFDiagCursor;
    case Edge::TR: case Edge::BL: return Qt::SizeBDiagCursor;
    default: return Qt::ArrowCursor;
    }
}

void GuestWindow::mousePressEvent(QMouseEvent *e) {
    // ★ Ctrl + 左键拖动 = 模拟双指捏合（双指缩放）。
    //   桌面没有触屏，这一条是"能不能捏"的唯一入口；必须放在所有命中测试**之前**，
    //   否则会先被当成普通点击/拖窗口。真实触控板的捏合走 event() 里的 QNativeGesture。
    if (e->button() == Qt::LeftButton && (e->modifiers() & Qt::ControlModifier)
        && (e->modifiers() & (Qt::ShiftModifier | Qt::AltModifier)) == 0 && inputReady()
        && contentSlot().contains(e->position())) {
        const QPointF gp = toGuestPoint(e->position());
        if (gp.x() >= 0 && pinchEnabledFromConfig()) {
            if (m_hasAnchor) {
                // 已有锚点 → 方案 2：第二指跟鼠标
                m_anchorPinching = true;
                anchorPinchBegin(gp);
            } else {
                // 还没有锚点：**拖动 = 老款方案 3（一指跟鼠标＋镜像）**；
                // 只点不动（抬手前没超过阈值）= 方案 2 的"设第一指"。
                m_pinchPending = true;
                m_pinchPendingAt = gp;
            }
            e->accept();
            return;
        }
    }
    // 标题栏三键 / 箭头 / 拖动 / 边缘缩放只对**左键**生效；右键、中键、侧键都是内容区的
    // 鼠标按键，语义交给 mouse-bind 策略（mouseButtonDown）。以前这里硬编码"右键=KEYCODE_BACK"，
    // 那样注入鼠标永远拿不到真实右键、真鼠标也没法转发，所以删掉了。
    const bool leftClick = e->button() == Qt::LeftButton;

    // 1) 标题栏三键（只有在画了标题栏时才有矩形）
    if (leftClick && !m_btnClose.isEmpty()) {
        if (m_btnClose.contains(e->position())) {
            qInfo().noquote() << QStringLiteral("guest 关闭（挂起）win=%1").arg(m_winId);
            suspendRemote();
            return;
        }
        if (m_btnMax.contains(e->position())) {
            toggleMaximize();
            return;
        }
        if (m_btnMin.contains(e->position())) {
            minimizeWindow();
            return;
        }
    }

    // 1.5) 标题栏正中的箭头：打开本窗口的设置面板
    if (leftClick && handleRect().contains(e->position())) {
        emit requestSettings(this);
        return;
    }

    // 1.6) 标题栏其余部分：一律"移动窗口"，**不走**边缘缩放。
    //      （放在 edgeAt 之前，否则标题栏上沿的缩放热区会把它吃掉）
    {
        const QRectF v = visibleRect();
        const double th = titleBarHeight();
        // 注意坐标是**窗口局部**：标题栏从阴影留白下沿（v.top()）开始算。
        // 少了 y >= v.top() 这一半，上面的阴影带也会被当成标题栏 → 顶边永远缩不了。
        if (leftClick && th > 0 && e->position().y() >= v.top()
            && e->position().y() <= v.top() + th) {
            if (windowState() & Qt::WindowMaximized) showNormal();
            if (windowHandle() && windowHandle()->startSystemMove()) {
                qInfo().noquote() << QStringLiteral("guest 标题栏拖动 win=%1").arg(m_winId);
                return;
            }
        }
    }

    // 2) 边缘/四角：整条交给 WM 做缩放（手感、吸附、多屏都白拿）
    const Edge edge = edgeAt(e->position());
    if (leftClick && edge != Edge::None && windowHandle()) {
        Qt::Edges flags;
        switch (edge) {
        case Edge::Top: flags = Qt::TopEdge; break;
        case Edge::Bottom: flags = Qt::BottomEdge; break;
        case Edge::Left: flags = Qt::LeftEdge; break;
        case Edge::Right: flags = Qt::RightEdge; break;
        case Edge::TL: flags = Qt::TopEdge | Qt::LeftEdge; break;
        case Edge::TR: flags = Qt::TopEdge | Qt::RightEdge; break;
        case Edge::BL: flags = Qt::BottomEdge | Qt::LeftEdge; break;
        case Edge::BR: flags = Qt::BottomEdge | Qt::RightEdge; break;
        default: break;
        }
        if (windowHandle()->startSystemResize(flags)) {
            qInfo().noquote() << QStringLiteral("guest 交给 WM 缩放 win=%1 edge=%2")
                                     .arg(m_winId).arg(int(edge));
            return;
        }
    }

    // 3) 顶部拖拽带：**只在有标题栏时**存在（那时它就是标题栏，1.6 已经处理过）。
    //    真全屏时不画标题栏，若还按 bandH(18dp) 抢内容区顶部，就成了"在 App 最上面
    //    那条横带上点不动、只能拖窗口"——内容区必须完整属于 App。
    const QRectF vis = visibleRect();
    const double dragBand = std::max(m_ui.dp(bandH), titleBarHeight());
    if (leftClick && titleBarHeight() > 0 && e->position().y() <= vis.top() + dragBand) {
        if (windowState() & Qt::WindowMaximized) {
            // 最大化时拖动先还原（和 Windows/macOS 一致），否则"全屏的窗口拖不动"
            showNormal();
        }
        if (windowHandle() && windowHandle()->startSystemMove()) {
            return;
        }
    }

    // 4) 内容区：三档鼠标各自的路径（黑边内不注入）
    if (!inputReady()) {
        qInfo().noquote() << QStringLiteral("guest 未就绪，点击不注入 win=%1 remote=%2 frame=%3")
                                 .arg(m_winId).arg(m_remoteReady).arg(m_frame.isNull() ? 0 : 1);
        QWidget::mousePressEvent(e);
        return;
    }
    const QPointF gp = toGuestPoint(e->position());
    if (gp.x() < 0) {
        QWidget::mousePressEvent(e);
        return;
    }
    mouseButtonDown(e->button(), gp, e->modifiers() & Qt::ShiftModifier);
}

void GuestWindow::leaveEvent(QEvent *e) {
    if (m_hoverMin || m_hoverMax || m_hoverClose) {
        m_hoverMin = m_hoverMax = m_hoverClose = false;
        update();
    }
    // 真鼠标档：指针离开窗口就不能再攥着不放（离得开说明捕获已被系统解开，或用户甩出去了）
    if (m_relative) endRelativeCapture("leave");
    QWidget::leaveEvent(e);
}

void GuestWindow::mouseMoveEvent(QMouseEvent *e) {
    if (m_anchorPinching) {                // 方案 2：第二指跟随鼠标
        const QPointF gp = toGuestPoint(e->position());
        if (gp.x() >= 0) anchorPinchUpdate(gp);
        e->accept();
        return;
    }
    if (m_pinchPending || m_dragPinch) {   // 方案 3：Ctrl+拖动 = 一指跟鼠标、另一指镜像
        const QPointF gp = toGuestPoint(e->position());
        if (gp.x() >= 0) {
            if (m_pinchPending) {
                const double d = std::hypot(gp.x() - m_pinchPendingAt.x(),
                                            gp.y() - m_pinchPendingAt.y());
                if (d < 24.0) { e->accept(); return; }   // 还没滑够：这一步只是"点击"候选
                m_pinchPending = false;
                m_dragPinch = true;
                pinchBegin(gp, d);
            }
            pinchUpdate(gp);
        }
        e->accept();
        return;
    }
    // 真鼠标相对模式：只发增量。指针每帧都要回中，否则一路推下去就出了窗口，
    // 捕获一旦被系统解开，后面的位移就全丢了（表现就是"鼠标走到边上就不动了"）。
    if (m_mouseMode == MouseMode::MouseUhid && m_relative) {
        const QPoint cur = QCursor::pos();
        const int dx = cur.x() - m_relAnchor.x();
        const int dy = cur.y() - m_relAnchor.y();
        if (dx || dy) {
            QCursor::setPos(m_relAnchor);   // 先回中：回中引发的下一个 move 增量=0，不会自激
            sendRelative(dx, dy, 0, 0);
        }
        return;
    }
    // 三键悬停高亮（只在标题栏可见时有效）
    const bool hMin = !m_btnMin.isEmpty() && m_btnMin.contains(e->position());
    const bool hMax = !m_btnMax.isEmpty() && m_btnMax.contains(e->position());
    const bool hClose = !m_btnClose.isEmpty() && m_btnClose.contains(e->position());
    if (hMin != m_hoverMin || hMax != m_hoverMax || hClose != m_hoverClose) {
        m_hoverMin = hMin;
        m_hoverMax = hMax;
        m_hoverClose = hClose;
        update();
    }
    if (m_gesture == Gesture::Idle) {
        const Edge edge = edgeAt(e->position());
        setCursor(edge == Edge::None ? Qt::ArrowCursor : cursorFor(edge));
        // 注入鼠标：无按键 = hover（MOUSE 0），有按键 = move（MOUSE 3）。
        // **不再拍平成 TOUCH**：拍平后设备侧拿不到 SOURCE_MOUSE，浏览器类 App 会把
        // hover/光标当成手指，拖拽选中、链接悬停全不对。
        if (m_mouseMode == MouseMode::MouseSdk && inputReady() && edge == Edge::None) {
            const qint64 now0 = QDateTime::currentMSecsSinceEpoch();
            if (now0 - m_lastMoveMs >= kMoveThrottleMs) {
                const QPointF gp0 = toGuestPoint(e->position());
                if (gp0.x() >= 0) {
                    m_lastMoveMs = now0;
                    m_lastGuestPt = gp0;
                    m_session->mouse(m_winId, m_buttons ? 3 : 0, gp0.x(), gp0.y(), m_buttons,
                                     0, 0, 0, -1);
                }
            }
        }
        return;
    }
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (now - m_lastMoveMs < kMoveThrottleMs) return;
    const QPointF gp = toGuestPoint(e->position());
    if (gp.x() < 0) return;                  // 拖出黑边不注入
    m_gesture = Gesture::Drag;
    m_lastMoveMs = now;
    m_lastGuestPt = gp;
    injectMove(gp);
}

void GuestWindow::mouseReleaseEvent(QMouseEvent *e) {
    if (m_anchorPinching) {                // 方案 2 收尾
        anchorPinchEnd();
        m_anchorPinching = false;
        e->accept();
        return;
    }
    if (m_dragPinch) {                     // 方案 3 收尾
        pinchEnd();
        m_dragPinch = false;
        e->accept();
        return;
    }
    if (m_pinchPending) {                  // 没拖动 → 这次点击 = 方案 2 设第一指
        m_pinchPending = false;
        m_anchorGuest = m_pinchPendingAt;
        m_hasAnchor = true;
        toastStatus(QStringLiteral("已设第一指 (%1,%2)：再 Ctrl+点击并拖动第二指；"
                                   "或直接 Ctrl+拖动做捏合")
                            .arg((int)m_anchorGuest.x()).arg((int)m_anchorGuest.y()), 3000);
        qInfo().noquote() << QStringLiteral("guest 捏合(两点) 设锚点 win=%1 (%2,%3)")
                                 .arg(m_winId).arg((int)m_anchorGuest.x())
                                 .arg((int)m_anchorGuest.y());
        e->accept();
        return;
    }
    if (!buttonBit(e->button())) {
        QWidget::mouseReleaseEvent(e);
        return;
    }
    // 位置优先用当下换算结果；若指针已拖到黑边（换算失败）就用最后一次的有效点。
    QPointF gp = toGuestPoint(e->position());
    if (gp.x() < 0) gp = m_lastGuestPt;
    mouseButtonUp(e->button(), gp);
    e->accept();
}

// Qt/Android/HID 三家的按键位在本项目用到的 5 个键上数值完全相同（1/2/4/8/16），
// 所以一个位图就能同时喂 MOUSE（Android buttonState）和 UMOUSE（HID buttons）。
int GuestWindow::buttonBit(Qt::MouseButton b) {
    switch (b) {
    case Qt::LeftButton: return 1;     // PRIMARY / HID left
    case Qt::RightButton: return 2;    // SECONDARY / HID right
    case Qt::MiddleButton: return 4;   // TERTIARY / HID middle
    case Qt::XButton1: return 8;       // BACK / HID button 4
    case Qt::XButton2: return 16;      // FORWARD / HID button 5
    default: return 0;
    }
}

int GuestWindow::buttonSlot(Qt::MouseButton b) {
    switch (b) {
    case Qt::LeftButton: return 0;
    case Qt::RightButton: return 1;
    case Qt::MiddleButton: return 2;
    case Qt::XButton1: return 3;
    case Qt::XButton2: return 4;
    default: return 0;
    }
}

void GuestWindow::mouseButtonDown(Qt::MouseButton b, const QPointF &gp, bool shift) {
    const int bit = buttonBit(b);
    if (!bit) return;
    m_lastGuestPt = gp;

    const MouseBind bind = bindingFor(m_mouseMode, b, shift, m_rightClick);
    if (bind != MouseBind::Click) {
        // 绑定成导航键：按下发 DOWN，抬起补 UP（mouseButtonUp 里按 m_bindKey 对账）
        if (bind == MouseBind::Notif) {
            if (m_session && m_winId >= 0) m_session->notif(m_winId);
            m_bindKey[buttonSlot(b)] = 0;      // 通知栏无按下/抬起语义
            qInfo().noquote() << QStringLiteral("guest 鼠标绑定 btn=%1 → NOTIF shift=%2 win=%3")
                                     .arg(bit).arg(shift ? 1 : 0).arg(m_winId);
            return;
        }
        const int kc = keycodeForBind(bind);
        if (m_session && m_winId >= 0) m_session->key(m_winId, 0, kc, 0);
        m_bindKey[buttonSlot(b)] = kc;
        qInfo().noquote() << QStringLiteral("guest 鼠标绑定 btn=%1 → KEYCODE_%2 shift=%3 win=%4")
                                 .arg(bit).arg(kc).arg(shift ? 1 : 0).arg(m_winId);
        return;
    }

    if (m_mouseMode == MouseMode::Touch) {
        // 触摸档只有一根手指：左键 = 按下（老手感）。
        if (b == Qt::LeftButton) {
            m_gesture = Gesture::Press;
            m_downMs = QDateTime::currentMSecsSinceEpoch();
            m_lastMoveMs = m_downMs;
            injectDown(gp);
            return;
        }
        // 右键选「穿透」时触摸语义下本来就没有右键，所以改走 MOUSE
        // （SOURCE_MOUSE + SECONDARY），否则用户永远拿不到 App 的上下文菜单。
        if (b == Qt::RightButton && m_rightClick == RightClick::Passthrough) {
            m_buttons |= bit;
            m_session->mouse(m_winId, 1, gp.x(), gp.y(), m_buttons, 0, 0, 0, bit);
            qInfo().noquote() << QStringLiteral("guest 右键穿透(MOUSE) btn=%1 actionBtn=%1 win=%2 buttons=%3")
                                     .arg(bit).arg(m_winId).arg(m_buttons);
        }
        return;
    }

    m_buttons |= bit;
    if (m_mouseMode == MouseMode::MouseSdk) {
        // actionButton 必须单独带：设备侧靠它发 ACTION_BUTTON_PRESS/BUTTON_RELEASE，
        // Chrome 这类 App 只认这一对（只看 ACTION_DOWN 是不够的）。
        m_session->mouse(m_winId, 1, gp.x(), gp.y(), m_buttons, 0, 0, 0, bit);
        qInfo().noquote() << QStringLiteral("guest 鼠标按下 btn=%1 actionBtn=%2 win=%3 buttons=%4")
                                 .arg(bit).arg(bit).arg(m_winId).arg(m_buttons);
    } else {
        // 真鼠标：进入相对模式前先捕获指针（隐藏光标 + 回中），否则光标会跑出窗口
        beginRelativeCapture("click");
        m_session->mouseUhid(m_winId, m_buttons, 0, 0, 0, 0);
        qInfo().noquote() << QStringLiteral("uhid 相对 dx=0 dy=0 btn=%1 win=%2 按下")
                                 .arg(m_buttons).arg(m_winId);
    }
}

void GuestWindow::mouseButtonUp(Qt::MouseButton b, const QPointF &gp) {
    const int bit = buttonBit(b);
    if (!bit) return;

    // 按下时被绑成导航键的：这里只补一个 KEY UP（绝不把抬起再当成一次点击）
    if (const int kc = m_bindKey[buttonSlot(b)]) {
        m_bindKey[buttonSlot(b)] = 0;
        if (m_session && m_winId >= 0) m_session->key(m_winId, 1, kc, 0);
        return;
    }

    if (m_mouseMode == MouseMode::Touch) {
        if (b == Qt::LeftButton) {
            if (m_gesture == Gesture::Idle) return;
            m_gesture = Gesture::Idle;
            injectUp(m_lastGuestPt);
            return;
        }
        // 触摸档的「穿透」右键：抬起要和按下成对（否则 App 那边一直按着）
        if (b == Qt::RightButton && (m_buttons & bit)) {
            m_buttons &= ~bit;
            m_session->mouse(m_winId, 2, gp.x(), gp.y(), m_buttons, 0, 0, 0, bit);
            qInfo().noquote() << QStringLiteral("guest 右键穿透抬起 btn=%1 win=%2 buttons=0")
                                     .arg(bit).arg(m_winId);
        }
        return;
    }

    m_buttons &= ~bit;
    if (m_mouseMode == MouseMode::MouseSdk) {
        m_session->mouse(m_winId, 2, gp.x(), gp.y(), m_buttons, 0, 0, 0, bit);
        qInfo().noquote() << QStringLiteral("guest 鼠标抬起 btn=%1 actionBtn=%2 win=%3 buttons=%4")
                                 .arg(bit).arg(bit).arg(m_winId).arg(m_buttons);
    } else {
        m_session->mouseUhid(m_winId, m_buttons, 0, 0, 0, 0);
        qInfo().noquote() << QStringLiteral("uhid 相对 dx=0 dy=0 btn=%1 win=%2 抬起")
                                 .arg(m_buttons).arg(m_winId);
        if (!m_buttons) endRelativeCapture("release");
    }
}

void GuestWindow::beginRelativeCapture(const char *why) {
    if (m_relative) return;
    m_relative = true;
    grabMouse();                 // 指针不再离开窗口：相对模式下必须有它，否则光标跑到别的窗口
    setCursor(Qt::BlankCursor);  // 指针位置无意义（每帧都回中），藏着才对
    m_relAnchor = mapToGlobal(contentSlot().center().toPoint());
    QCursor::setPos(m_relAnchor);
    qInfo().noquote() << QStringLiteral("guest 捕获鼠标 win=%1 why=%2 anchor=%3,%4")
                             .arg(m_winId).arg(QLatin1String(why))
                             .arg(m_relAnchor.x()).arg(m_relAnchor.y());
}

void GuestWindow::endRelativeCapture(const char *why) {
    if (!m_relative) return;
    m_relative = false;
    releaseMouse();   // Qt6 叫 releaseMouse（Qt5 的 ungrabMouse 已删）
    unsetCursor();
    qInfo().noquote() << QStringLiteral("guest 释放鼠标捕获 win=%1 why=%2")
                             .arg(m_winId).arg(QLatin1String(why));
}

void GuestWindow::sendRelative(int dx, int dy, double vwheel, double hwheel) {
    if (!m_session || m_winId < 0) return;
    m_session->mouseUhid(m_winId, m_buttons, dx, dy, vwheel, hwheel);
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    // 位移事件是 60Hz 量级，逐条打日志会把日志刷成几 MB；200ms 一条
    // （有按键/滚轮时立刻打：这些是验收要看的关键行）
    if (m_buttons != 0 || vwheel != 0 || hwheel != 0 || now - m_lastRelLogMs >= 200) {
        m_lastRelLogMs = now;
        qInfo().noquote() << QStringLiteral("uhid 相对 dx=%1 dy=%2 btn=%3 win=%4 vw=%5 hw=%6")
                                 .arg(dx).arg(dy).arg(m_buttons).arg(m_winId)
                                 .arg(vwheel, 0, 'f', 3).arg(hwheel, 0, 'f', 3);
    }
}

void GuestWindow::injectDown(const QPointF &gp) {
    if (!m_session || m_winId < 0) return;
    // 触摸档一律当手指（isMouse=0）：设备侧据此走 SOURCE_TOUCHSCREEN，
    // 这是现有 App 的主力路径，不能因为多了鼠标档位而变语义。
    m_session->touch(m_winId, 0, gp.x(), gp.y(), 0, false);
}

void GuestWindow::injectMove(const QPointF &gp) {
    if (!m_session || m_winId < 0) return;
    m_session->touch(m_winId, 1, gp.x(), gp.y(), 0, false);
}

void GuestWindow::injectUp(const QPointF &gp) {
    if (!m_session || m_winId < 0) return;
    const qint64 held = QDateTime::currentMSecsSinceEpoch() - m_downMs;
    const int extra = int(kMinHoldMs - held);
    auto sendUp = [this, gp] {
        if (m_session && m_winId >= 0) m_session->touch(m_winId, 2, gp.x(), gp.y(), 0, false);
    };
    if (extra > 0) {
        QTimer::singleShot(extra, this, sendUp);
        qInfo().noquote() << QStringLiteral("guest 抬手 win=%1 held=%2ms 补齐到%3ms")
                                 .arg(m_winId).arg(held).arg(kMinHoldMs);
    } else {
        sendUp();
        qInfo().noquote() << QStringLiteral("guest 抬手 win=%1 held=%2ms").arg(m_winId).arg(held);
    }
}

void GuestWindow::wheelEvent(QWheelEvent *e) {
    const QPoint ang = e->angleDelta();
    // 方案 1：Ctrl + 滚轮 = 以鼠标位置为中心的步进捏合（全局开关 pinch_enabled 控制）
    if (inputReady() && (e->modifiers() & Qt::ControlModifier) && ang.y() != 0
        && pinchEnabledFromConfig()) {
        const QPointF gp = toGuestPoint(e->position());
        if (gp.x() >= 0) {
            wheelPinchStep(ang.y() > 0 ? +1 : -1, gp);
            e->accept();
            return;
        }
    }
    if (!inputReady() || (ang.y() == 0 && ang.x() == 0)) {
        QWidget::wheelEvent(e);
        return;
    }
    // Qt：angleDelta().y() > 0 = 滚轮向上。Android：AXIS_VSCROLL > 0 = 向上滚（看更早的内容）。
    // 所以"标准"方向就是同号直传（与 scrcpy 的 `vscroll = SDL wheel y` 完全一致）。
    // 以前这里多取了一次反，表现为"滚轮往上推，列表往下走"。
    const double sign = wheel::natural() ? -1.0 : 1.0;
    const double vs = sign * ang.y() / 120.0;
    const double hs = sign * ang.x() / 120.0;
    if (m_mouseMode == MouseMode::MouseUhid) {
        // 真鼠标：滚轮也走 UMOUSE。这里故意送小数（不足一格的部分），
        // 设备侧做残差累积；主机四舍五入的话慢速滚动会一格都发不出去。
        sendRelative(0, 0, vs, hs);
        qInfo().noquote() << QStringLiteral("guest 滚轮 win=%1 真鼠标 vw=%2 hw=%3 natural=%4")
                                 .arg(m_winId).arg(vs, 0, 'f', 3).arg(hs, 0, 'f', 3)
                                 .arg(wheel::natural());
        e->accept();
        return;
    }
    const QPointF gp = toGuestPoint(e->position());
    if (gp.x() < 0) {
        QWidget::wheelEvent(e);
        return;
    }
    // act=4 = 滚轮事件；带当前 buttons（拖拽中滚轮才是合法的）
    m_session->mouse(m_winId, 4, gp.x(), gp.y(), m_buttons, 0, vs, hs);
    qInfo().noquote() << QStringLiteral("guest 滚轮 win=%1 act=4 vs=%2 hs=%3 natural=%4 at %5,%6")
                             .arg(m_winId).arg(vs, 0, 'f', 3).arg(hs, 0, 'f', 3)
                             .arg(wheel::natural())
                             .arg(int(gp.x())).arg(int(gp.y()));
    e->accept();
}

// 全局开关：系统设置（托盘菜单）里的「捏合手势」，值在 app.conf。
// 每次起手势时现读一次 → 托盘改完立刻对**已开着的窗口**生效（窗口在各自子进程里，
// 靠消息同步反而复杂）。
bool GuestWindow::pinchEnabledFromConfig() {
    return QSettings(QStringLiteral("androdesk"), QStringLiteral("app"))
        .value(QStringLiteral("pinch_enabled"), true).toBool();
}

// 旋转后的逻辑屏尺寸（= App 自己的坐标系）
QSizeF GuestWindow::logicalSize() const {
    const int w = m_frame.width(), h = m_frame.height();
    if (w <= 0 || h <= 0) return QSizeF(1080, 1920);
    const bool land = (m_rot & 1) == 1;
    return land ? QSizeF(h, w) : QSizeF(w, h);
}

// 初始两指间距：**放大 短边/4、捏合 短边/3**（用户定稿：捏合要更多收缩余量）。
double GuestWindow::pinchInitialSpan(bool zoomIn) const {
    const QSizeF ls = logicalSize();
    const double shortSide = std::min(ls.width(), ls.height());
    return std::max(24.0, shortSide / (zoomIn ? 4.0 : 3.0));
}

// ---------------------------------------------------------------- 双指捏合（缩放）
// 设备侧通道早就有了（Ctl.MULTI → Inject.touchMulti 构造完整的多指 MotionEvent），
// 缺的一直是宿主侧"怎么产生两根手指"。规则（用户定稿 + 实测）：
//   ① p0 = 当前指针位置；p1 = **p0 关于按下点（中心）的中心对称点**，
//      所以间距 = 2 × 指针到中心的距离，拖动方向就是张合方向（不再固定成竖直摆放）；
//   ② ACTION_DOWN / ACTION_UP **只能带一个指针**：带两个时平台会把事件压成单指
//      （实测：探针只收到 `ptrs=1 p1=…`，App 永远看不到两指 → 捏不动）；
//   ③ 序列：DOWN(1 指) → POINTER_DOWN(2 指) → MOVE×N(2 指) → POINTER_UP(2 指) → UP(1 指)；
//   ④ 间距用**逻辑像素**（toGuestPoint 的输出），旋转/裁切/黑边都由几何层处理。

void GuestWindow::sendPinch(int action, int actionIndex, const QPointF &a, const QPointF &b,
                            qint64 downMs, bool singlePointer) {
    if (!m_session) return;
    QList<int> ids;
    QList<float> xs;
    QList<float> ys;
    ids << 0; xs << (float)a.x(); ys << (float)a.y();
    if (!singlePointer) {
        ids << 1; xs << (float)b.x(); ys << (float)b.y();
    }
    m_session->touchMulti(m_winId, action, actionIndex, downMs, ids, xs, ys);
}

void GuestWindow::pinchBegin(const QPointF &guestPt, double startDist) {
    Q_UNUSED(startDist);
    m_pinchOn = true;
    // ★ 关键：**一根手指就落在鼠标位置**（用户要求），而初始间距仍要是 短边/5。
    //   做法是把对称中心从"按下点"沿拖动方向反推 half 距离：
    //     C = 当前点 − dir × (短边/5/2)，p0 = 当前点，p1 = 2C − p0
    //   这样起手那一帧：p0 与鼠标重合、间距正好 = 短边/5、且之后不会再突跳。
    const double half = pinchInitialSpan() / 2.0;
    QPointF dir = guestPt - m_pinchPendingAt;
    const double len = std::hypot(dir.x(), dir.y());
    dir = (len < 1e-3) ? QPointF(0.0, -1.0) : dir / len;
    m_pinchCenter = guestPt - dir * half;
    m_pinchP0 = guestPt;                          // 手指 = 鼠标位置
    m_pinchP1 = m_pinchCenter * 2.0 - m_pinchP0;  // 另一根关于中心对称
    m_pinchSpan = std::hypot(m_pinchP0.x() - m_pinchP1.x(), m_pinchP0.y() - m_pinchP1.y());
    m_pinchBaseRadius = half;
    m_pinchSentSpan = -1;
    m_pinchLastMoveMs = 0;
    m_pinchDownMs = QDateTime::currentMSecsSinceEpoch();
    // DOWN 只带 p0（带两指平台会压成单指）；随后 POINTER_DOWN 才把第二指加进来
    sendPinch(0, 0, m_pinchP0, m_pinchP1, m_pinchDownMs, /*singlePointer=*/true);
    sendPinch(5, 1, m_pinchP0, m_pinchP1, m_pinchDownMs, /*singlePointer=*/false);
    qInfo().noquote() << QStringLiteral("guest 双指捏合开始 win=%1 p0=(%2,%3) 中心=(%4,%5) 间距=%6")
                             .arg(m_winId).arg((int)m_pinchP0.x()).arg((int)m_pinchP0.y())
                             .arg((int)m_pinchCenter.x()).arg((int)m_pinchCenter.y())
                             .arg((int)m_pinchSpan);
}

void GuestWindow::pinchUpdate(const QPointF &guestPt) {
    // p0 始终跟着鼠标；p1 = p0 关于中心 C 的对称点。间距 = 2 × |p0 − C|，
    // 于是"往外拖 = 张开"、"往回拖 = 收拢"，且起手时 p0 与鼠标重合（用户要求）。
    const QPointF p0 = guestPt;
    const QPointF p1(m_pinchCenter.x() * 2.0 - p0.x(), m_pinchCenter.y() * 2.0 - p0.y());
    const double span = std::hypot(p0.x() - p1.x(), p0.y() - p1.y());
    if (span < 4.0) return;                        // 两指几乎重合：不再发（数值保护）
    if (std::abs(span - m_pinchSentSpan) < 0.5) return;   // 完全没变才抑制，拖动中其余都发
    m_pinchP0 = p0;
    m_pinchP1 = p1;
    m_pinchSpan = span;
    m_pinchSentSpan = span;
    m_pinchLastMoveMs = QDateTime::currentMSecsSinceEpoch();
    sendPinch(1, 0, m_pinchP0, m_pinchP1, m_pinchDownMs, /*singlePointer=*/false);  // ACTION_MOVE
    qInfo().noquote() << QStringLiteral("guest 捏合 win=%1 间距=%2 p0=(%3,%4) p1=(%5,%6)")
                             .arg(m_winId).arg((int)span)
                             .arg((int)p0.x()).arg((int)p0.y())
                             .arg((int)p1.x()).arg((int)p1.y());
}

void GuestWindow::pinchEnd() {
    if (!m_pinchOn) return;
    sendPinch(6, 1, m_pinchP0, m_pinchP1, m_pinchDownMs, /*singlePointer=*/false);  // POINTER_UP idx1
    sendPinch(2, 0, m_pinchP0, m_pinchP1, m_pinchDownMs, /*singlePointer=*/true);   // ACTION_UP
    qInfo().noquote() << QStringLiteral("guest 双指捏合结束 win=%1 最终间距=%2")
                             .arg(m_winId).arg((int)m_pinchSpan);
    m_pinchOn = false;
}

// ============================ 方案 1：Ctrl + 滚轮 ============================
// 以**鼠标位置**为中心做"步进捏合"：每格 ±8% 间距，中间用 16ms 的补间把它拆成几步发出去，
// 并且每一步给角度加一点随机抖动（±0.03 rad）、半径加 ±0.5% 抖动 ——
// 纯直线的间距变化在 App 的 ScaleGestureDetector 里很像脚本，抖动一下更接近人手。

// 滚轮捏合的间距下限：太小（<~48px）时很多 App 会把两指判成"两指滚动"而不是缩放。
static constexpr double kWpMinSpan = 48.0;

void GuestWindow::wheelPinchStep(int notches, const QPointF &centerGuest) {
    if (!pinchEnabledFromConfig() || !m_session || notches == 0) return;
    if (!m_wpTimer) {
        m_wpTimer = new QTimer(this);
        m_wpTimer->setInterval(16);
        connect(m_wpTimer, &QTimer::timeout, this, [this] { wheelPinchTick(); });
    }
    if (!m_wpIdle) {
        m_wpIdle = new QTimer(this);
        m_wpIdle->setSingleShot(true);
        m_wpIdle->setInterval(700);
        connect(m_wpIdle, &QTimer::timeout, this, [this] { wheelPinchEnd("idle"); });
    }
    m_wpIdle->start();

    if (!m_wpOn) {
        m_wpOn = true;
        m_wpCenter = centerGuest;
        // ★ 每次 Ctrl 会话都从初始间距重新起手（用户定稿：间距不允许叠加）。
        //   每次都是**全新的手势**（DOWN/POINTER_DOWN），App 的 ScaleGestureDetector
        //   在 POINTER_DOWN 时重置基线，所以回到初始值不会造成"缩放被拉回去"。
        //   放大起手用 短边/4、捏合起手用 短边/3（捏合要有更多收缩余量）。
        m_wpSpan = pinchInitialSpan(notches > 0);
        m_wpTarget = m_wpSpan;
        m_wpBurstStart = m_wpSpan;
        m_wpFactor = 1.0;
        m_wpStartPos = centerGuest;
        // 方向：**每次手势随机一个 ±15° 的倾角，然后整段手势固定不变**。
        //   全竖直太死板（用户反馈"只能垂直上下"）；
        //   而"按鼠标位置实时算方向"又会转起来（曾出现 90° 级转向）。
        //   固定的小倾角同时满足：不呆板 + 路径是直线 + 偏移永远 ≤15°。
        const double tilt = (QRandomGenerator::global()->generateDouble() - 0.5) * 2.0 * 0.2618;
        m_wpBaseAngle = -1.5707963 + tilt;      // -90° + (±15°)
        m_wpAngleOffset = tilt;
        m_wpAngle = m_wpBaseAngle;
        m_pinchDownMs = QDateTime::currentMSecsSinceEpoch();
        // 起手：两指关于鼠标点对称（DOWN 只带 p0，随后 POINTER_DOWN 加第二指）
        const QPointF p0 = m_wpCenter + QPointF(std::cos(m_wpAngle), std::sin(m_wpAngle))
                                            * (m_wpSpan / 2.0);
        const QPointF p1 = m_wpCenter * 2.0 - p0;
        sendPinch(0, 0, p0, p1, m_pinchDownMs, /*singlePointer=*/true);
        sendPinch(5, 1, p0, p1, m_pinchDownMs, /*singlePointer=*/false);
        qInfo().noquote() << QStringLiteral("guest 捏合(滚轮) 开始 win=%1 中心=(%2,%3) 间距=%4")
                                 .arg(m_winId).arg((int)m_wpCenter.x())
                                 .arg((int)m_wpCenter.y()).arg((int)m_wpSpan);
    }
    // 放大 10%/格、缩小 7%/格。倍率在**本轮内累积**（不是每次拿 target 再乘），
    // 所以同一个手势里滚 N 格就是 ×1.10^N，不会出现"每格都被最小步长再加一遍"的叠加。
    const double ratio = (notches > 0) ? std::pow(1.10, double(notches))
                                       : std::pow(0.93, double(-notches));
    m_wpFactor *= ratio;
    double target = m_wpBurstStart * m_wpFactor;
    // ★ 本轮总变化至少"逻辑屏短边的 5%"（1080 屏 ≈ 54px）：
    //   ScaleGestureDetector 的 spanSlop 约 16dp（420dpi ≈ 42px），变化量不过它就不会缩放。
    //   注意这里算的是"相对本轮起手间距"的总量，滚多格时倍率早就超过了，不会再叠加。
    const double minDelta = 0.05 * std::min(double(m_frame.width()), double(m_frame.height()));
    if (std::abs(target - m_wpBurstStart) < minDelta) {
        target = m_wpBurstStart + (notches > 0 ? minDelta : -minDelta);
    }
    // ★ 手势开始后**方向固定**（竖直），绝不因为鼠标位置变化而改。
    //   之前是"按 起点→当前鼠标 算方向"，鼠标一横移方向就跟着转（限幅也没用：
    //   用户实测能看到 90° 级别的转向），两指连线像在旋转，观感很怪。
    //   现在一次滚轮捏合里两指只沿竖直方向张合，路径是一条直线。
    // 方向沿用"本手势开始时定下的固定倾角"，这里不再改动
    m_wpAngle = m_wpBaseAngle;
    // 半径必须让**两指都留在屏内**：沿当前方向能放下多大半径就多大
    const QSizeF ls = logicalSize();
    const double cx = m_wpCenter.x(), cy = m_wpCenter.y();
    const double dx = std::abs(std::cos(m_wpAngle)), dy = std::abs(std::sin(m_wpAngle));
    double rMax = 4096.0;
    if (dx > 1e-4) rMax = std::min(rMax, std::min(cx, ls.width() - cx) / dx);
    if (dy > 1e-4) rMax = std::min(rMax, std::min(cy, ls.height() - cy) / dy);
    m_wpMaxRadius = std::max(24.0, rMax);          // 至少给 24px 半径，否则中心贴边时捏不了
    m_wpTarget = qBound(kWpMinSpan, target, std::min(8192.0, m_wpMaxRadius * 2.0));
    // 滚轮速度自适应：滚得快（一次好几格）时补间步子大、收得也快；
    // 慢滚时步子小，缩放手感更细腻。speed 是"每事件格数"的滑动平均。
    const double mag = std::abs(double(notches));
    m_wpSpeed = std::clamp(m_wpSpeed * 0.6 + mag * 0.4, 0.2, 8.0);
    if (!m_wpTimer->isActive()) m_wpTimer->start();
    qInfo().noquote() << QStringLiteral("guest 捏合(滚轮) 目标=%1 速度=%2 固定倾角=%3°")
                             .arg((int)m_wpTarget).arg(m_wpSpeed, 0, 'f', 2)
                             .arg(m_wpAngleOffset * 57.29578, 0, 'f', 1);
}

void GuestWindow::wheelPinchTick() {
    if (!m_wpOn) { if (m_wpTimer) m_wpTimer->stop(); return; }
    // 补间比例随速度放大：慢滚 0.25（细腻）、快滚最高 0.60
    const double frac = std::clamp(0.25 + 0.10 * m_wpSpeed, 0.25, 0.60);
    double stepSpan = (m_wpTarget - m_wpSpan) * frac;
    // 每帧最多走当前间距的 6%：否则一次"快滚"会让单帧间距跳变很大，
    // App 的 ScaleGestureDetector 会把它当成一次**极快的捏合**（用户反馈的现象）。
    const double maxStep = m_wpSpan * 0.06;
    if (std::abs(stepSpan) > maxStep) stepSpan = (stepSpan > 0 ? maxStep : -maxStep);
    m_wpSpan += stepSpan;
    // ★ 抖动只作用在**角度**上，绝不再抖半径：
    //   半径抖动会让"本应一直放大"的间距出现 ±0.2% 的回退，
    //   App 那边看到的就是"放大里夹着一次极小的反向捏合"。
    //   角度漂移只改变两指的朝向，间距（= 2×半径）严格单调朝目标走。
    // 角度已由"起点→当前位置"决定（限幅 ±15°），这里**不再叠加随机抖动**：
    // 抖动只会让手指沿弧线前后蹭，路径看起来就是"回头"（用户反馈）。
    const double r = std::min(m_wpSpan * 0.5, m_wpMaxRadius);
    const QPointF p0 = m_wpCenter + QPointF(std::cos(m_wpAngle), std::sin(m_wpAngle)) * r;
    const QPointF p1 = m_wpCenter * 2.0 - p0;
    sendPinch(1, 0, p0, p1, m_pinchDownMs, /*singlePointer=*/false);
    qInfo().noquote() << QStringLiteral("guest 捏合(滚轮) win=%1 间距=%2 角度=%3 偏移=%4°")
                             .arg(m_winId).arg((int)m_wpSpan)
                             .arg(m_wpAngle, 0, 'f', 3)
                             .arg(m_wpAngleOffset * 57.29578, 0, 'f', 1);
    if (std::abs(m_wpTarget - m_wpSpan) < 0.8 || std::abs(m_wpTarget - m_wpSpan) < m_wpTarget * 0.002)
        m_wpTimer->stop();
}

// Ctrl 松开（或再次按下）时调用：立刻收尾当前滚轮捏合，并把间距标记为"下次重新从 短边/4 起手"。
// 用户要求：**重新按下 Ctrl 再滚轮 = 重新发起一次捏合**，不要沿用上次的间距。
void GuestWindow::wheelPinchResetForNewCtrl() {
    if (m_wpOn) wheelPinchEnd("ctrl");
    // 间距清零 → 下一次滚轮一定重新从"短边/4"起手（用户要求：不许跨会话叠加）。
    // 角度基准与偏移**保留**（偏移本身已被限幅在 ±15°，不需要每轮重置）。
    m_wpSpan = 0.0;
    m_wpTarget = 0.0;
    // ★ 只结束"这次手势"，但**保留当前间距**。
    //   如果这里把间距清零重置回 短边/4，下一次 Ctrl+滚轮 的 DOWN 就会从 270 起手，
    //   而 App 记着上一次已经放大到的间距（比如 324）→ 它会认为"又被捏回去了"，
    //   表现就是"松开 Ctrl 缩放回到起点"。新一轮从**当前间距接着走**就完全没有跳变。
    m_wpTarget = m_wpSpan;
}

void GuestWindow::wheelPinchEnd(const char *why) {
    if (!m_wpOn) return;
    // 收尾前把补间补完：滚轮可能刚滚完、补间还没走完就松开了 Ctrl，
    // 不补完的话"滚了多少"和"实际缩放了多少"会不一致（观感就是缩放被截断/回弹）。
    if (m_wpTimer && m_wpTimer->isActive() && std::abs(m_wpTarget - m_wpSpan) > 0.5) {
        m_wpSpan = m_wpTarget;
        const QPointF f0 = m_wpCenter + QPointF(std::cos(m_wpAngle), std::sin(m_wpAngle))
                                            * (m_wpSpan / 2.0);
        const QPointF f1 = m_wpCenter * 2.0 - f0;
        sendPinch(1, 0, f0, f1, m_pinchDownMs, /*singlePointer=*/false);
    }
    const QPointF p0 = m_wpCenter + QPointF(std::cos(m_wpAngle), std::sin(m_wpAngle))
                                        * (m_wpSpan / 2.0);
    const QPointF p1 = m_wpCenter * 2.0 - p0;
    sendPinch(6, 1, p0, p1, m_pinchDownMs, /*singlePointer=*/false);
    sendPinch(2, 0, p0, p1, m_pinchDownMs, /*singlePointer=*/true);
    if (m_wpTimer) m_wpTimer->stop();
    qInfo().noquote() << QStringLiteral("guest 捏合(滚轮) 结束 win=%1 最终间距=%2 why=%3")
                             .arg(m_winId).arg((int)m_wpSpan).arg(QString::fromUtf8(why));
    m_wpOn = false;
}

// ============================ 方案 2：Ctrl 两点锚定 ============================
// Ctrl+左键点第一处 = 设定第一根手指（锚点）；Ctrl+在第二处按住拖动 = 第二根手指跟随鼠标。
// 两个点就是两根手指的真实位置，间距 = 两点距离，所以"起点就是鼠标位置"，无任何折中。

void GuestWindow::anchorPinchBegin(const QPointF &second) {
    m_hasAnchor = true;                    // 锚点已由 mousePressEvent 记下
    m_pinchOn = true;
    m_pinchP0 = second;                    // 跟随鼠标的那一根
    m_pinchP1 = m_anchorGuest;             // 固定的那一根
    m_pinchDownMs = QDateTime::currentMSecsSinceEpoch();
    m_pinchSpan = std::hypot(m_pinchP0.x() - m_pinchP1.x(), m_pinchP0.y() - m_pinchP1.y());
    sendPinch(0, 0, m_pinchP0, m_pinchP1, m_pinchDownMs, /*singlePointer=*/true);
    sendPinch(5, 1, m_pinchP0, m_pinchP1, m_pinchDownMs, /*singlePointer=*/false);
    qInfo().noquote() << QStringLiteral("guest 捏合(两点) 开始 win=%1 p0=(%2,%3) 锚点=(%4,%5) 间距=%6")
                             .arg(m_winId).arg((int)second.x()).arg((int)second.y())
                             .arg((int)m_anchorGuest.x()).arg((int)m_anchorGuest.y())
                             .arg((int)m_pinchSpan);
}

void GuestWindow::anchorPinchUpdate(const QPointF &moved) {
    m_pinchP0 = moved;
    m_pinchP1 = m_anchorGuest;
    const double span = std::hypot(m_pinchP0.x() - m_pinchP1.x(), m_pinchP0.y() - m_pinchP1.y());
    if (span < 2.0) return;
    if (std::abs(span - m_pinchSpan) < 0.5) return;
    m_pinchSpan = span;
    sendPinch(1, 0, m_pinchP0, m_pinchP1, m_pinchDownMs, /*singlePointer=*/false);
}

void GuestWindow::anchorPinchEnd() {
    if (!m_pinchOn) return;
    sendPinch(6, 1, m_pinchP0, m_pinchP1, m_pinchDownMs, /*singlePointer=*/false);
    sendPinch(2, 0, m_pinchP0, m_pinchP1, m_pinchDownMs, /*singlePointer=*/true);
    qInfo().noquote() << QStringLiteral("guest 捏合(两点) 结束 win=%1 最终间距=%2")
                             .arg(m_winId).arg((int)m_pinchSpan);
    m_pinchOn = false;
    m_hasAnchor = false;                   // 一次用完就清掉，避免误用旧锚点
}

// 触控板/触摸屏的原生手势：Zoom = 捏合。这类手势没有明确的"结束"事件，
// 所以每次事件都重置一个 200ms 静默计时器，超时就当抬手（否则 App 会一直停在两指按下态）。
bool GuestWindow::event(QEvent *ev) {
    if (ev->type() == QEvent::NativeGesture && inputReady() && pinchEnabledFromConfig()) {
        auto *g = static_cast<QNativeGestureEvent *>(ev);
        if (g->gestureType() == Qt::ZoomNativeGesture) {
            const QPointF gp = toGuestPoint(QPointF(g->position()));
            if (gp.x() >= 0) {
                if (!m_pinchOn) {
                    // 触控板缩放没有"拖动方向"，用按下点当中心、给固定初始半径
                    m_pinchCenter = gp;
                    m_pinchPendingAt = gp;
                    // 原生手势没有"起手距离"的概念（它直接给增量），这里给 1.0 占位
                    pinchBegin(gp, 1.0);
                }
                // value: >0 放大、<0 缩小（Qt 归一化增量）→ 沿"当前方向"把半径按比例缩放
                QPointF v = m_pinchP0 - m_pinchCenter;
                double r = std::hypot(v.x(), v.y());
                if (r < 1e-3) { v = QPointF(0, -1); r = 1.0; }   // 还没方向时给个默认，只为不除零
                // 触控板手势是"增量式"的：直接在基线上按比例缩放
                m_pinchBaseRadius = qBound(4.0, m_pinchBaseRadius * (1.0 + g->value()), 4000.0);
                r = m_pinchBaseRadius;
                m_pinchP0 = m_pinchCenter + v * (r / std::hypot(v.x(), v.y()));
                m_pinchP1 = m_pinchCenter * 2.0 - m_pinchP0;
                m_pinchSpan = r * 2.0;
                sendPinch(1, 0, m_pinchP0, m_pinchP1, m_pinchDownMs, /*singlePointer=*/false);
                if (!m_pinchIdleTimer) {
                    m_pinchIdleTimer = new QTimer(this);
                    m_pinchIdleTimer->setSingleShot(true);
                    connect(m_pinchIdleTimer, &QTimer::timeout, this, [this] {
                        if (m_pinchOn) {
                            qInfo().noquote()
                                << QStringLiteral("guest 捏合手势静默超时 → 收尾 win=%1").arg(m_winId);
                            pinchEnd();
                        }
                    });
                }
                m_pinchIdleTimer->start(200);
            }
        }
        ev->accept();
        return true;
    }
    return QWidget::event(ev);
}

void GuestWindow::keyPressEvent(QKeyEvent *e) {
    // 重新按下 Ctrl：上一轮滚轮捏合立刻收尾，并让下一次滚轮从"短边/4"重新起手
    if (e->key() == Qt::Key_Control && !e->isAutoRepeat()) wheelPinchResetForNewCtrl();
    // Ctrl+V 且**宿主剪贴板里是图片** → 把图发到手机相册，并**拦掉这次按键**。
    // 为什么必须拦：不拦的话 App 那边还会再执行一次自己的“粘贴”（粘的是设备旧剪贴板），
    // 用户看到的就是“发了一张图 + 又粘了一份旧文本”。
    // 边界（用户拍板）：
    //   · Ctrl+Shift+V 放行（逃生口：想走 App 自己的粘贴就用它）
    //   · 剪贴板同时有图又有文本 → 按图处理（拦）
    //   · 连按多次每次都发一张图（不去重）
    //   · auto-repeat 一律吞掉，只第一次真正发图（否则 App 会连着粘很多次）
    // 一键回退：ANDRODESK_PASTE_IMG_INTERCEPT=0 → 回到“发图 + 照样转发”的老行为
    if (e->key() == Qt::Key_V && (e->modifiers() & Qt::ControlModifier)
        && !(e->modifiers() & (Qt::AltModifier | Qt::ShiftModifier)) && inputReady()
        && !interceptDisabled()) {
        if (e->isAutoRepeat()) {
            // 重复事件：只有“剪贴板里确实是图（或图文件）”时才吞，
            // 否则纯文本剪贴板的 Ctrl+V 长按行为要保持原样（继续转发给 App）
            const QMimeData *md0 = QGuiApplication::clipboard()
                                       ? QGuiApplication::clipboard()->mimeData()
                                       : nullptr;
            if (md0 && (md0->hasImage() || md0->hasUrls())) {
                e->accept();
                return;
            }
        } else if (pushClipboardImage()) {  // true = 确实有图并发起了发送
            m_swallowVUp = true;           // 抬起也要配对吞掉，否则 App 收到孤立 keyUp
            qInfo().noquote() << QStringLiteral(
                                     "guest Ctrl+V 图片 → 已拦截不转发 win=%1（Ctrl+Shift+V 可走 App 自己粘贴）")
                                     .arg(m_winId);
            e->accept();
            return;
        }
        // 没图（纯文本）：下面照旧转发，行为不变
    }
    // 注意：宿主自己的快捷键（Alt+O/Alt+Shift+O/Alt+F/Alt+R/Ctrl+W/Ctrl+Alt+N）已经由
    // Shell 装在 qApp 上的事件过滤器吃掉了，走不到这里。所以这里**一律转发**——
    // 之前"带 Ctrl 就不发"的写法让 Ctrl+A/C/V/Z、Alt 组合全部失效。
    if (inputReady()) {
        int meta = 0;
        const int code = qtKeyToAndroid(e->key(), e->text(), &meta);
        if (code) {
            // repeat 透传：注入档下 Android 靠 KeyEvent.repeat 做长按重复，主机把 Qt 的
            // 自动重复计数递增着发下去；真键盘(uhid) 的重复由 Android 自己产生，
            // 主机再发一遍会变成"连击"，所以 uhid 档把自动重复整条丢弃。
            if (e->isAutoRepeat()) {
                ++m_keyRepeat;
                if (m_keyUhid) return;
            } else {
                m_keyRepeat = 0;
            }
            // 修饰键也照发：Android 输入法靠真实的 Shift 键事件切中英文
            m_session->key(m_winId, 0, code, meta, m_keyRepeat);
            m_keyLog = (m_keyLog + 1) % 40;    // 抽稀日志，避免刷屏
            if (m_keyLog == 0 || m_keyRepeat > 0)
                qInfo().noquote() << QStringLiteral("guest 按键 win=%1 code=%2 meta=0x%3 repeat=%4")
                                             .arg(m_winId).arg(code)
                                             .arg(meta, 0, 16).arg(m_keyRepeat);
            return;
        }
    }
    QWidget::keyPressEvent(e);
}

void GuestWindow::toastStatus(const QString &text, int ms) {
    setStatusText(text);
    // 只在“文案没被换掉”时清：万一这期间首帧失败/屏丢了把真实错误写进去，不能抹掉它
    QTimer::singleShot(ms, this, [this, text] {
        if (m_status == text) setStatusText(QString());
    });
}

// 把宿主剪贴板里的图片发给手机（落到相册目录）。
// 支持的两种来源：① 剪贴板里就是像素（截图工具/图像编辑器）② 剪贴板里是图片文件的 URL（文件管理器复制）。
// 返回 true = “剪贴板里确实是图片并且已经发起发送”（调用方据此决定要不要拦掉这次 Ctrl+V）。
bool GuestWindow::pushClipboardImage() {
    QClipboard *cb = QGuiApplication::clipboard();
    if (!cb) return false;
    const QMimeData *md = cb->mimeData();
    if (!md) return false;

    QImage img;
    if (md->hasImage()) {
        img = cb->image();
    } else if (md->hasUrls()) {
        for (const QUrl &u : md->urls()) {
            if (!u.isLocalFile()) continue;
            QImage tmp(u.toLocalFile());
            if (!tmp.isNull()) {
                img = tmp;
                break;
            }
        }
    }
    if (img.isNull()) return false;    // 剪贴板里没图片：保持原行为（只转发按键）

    QByteArray png;
    QBuffer buf(&png);
    buf.open(QIODevice::WriteOnly);
    if (!img.save(&buf, "PNG")) {
        toastStatus(QStringLiteral("剪贴板图片编码失败"), 3000);
        return true;                   // 确实有图（只是编码失败）：仍然拦掉按键，不要再去粘旧文本
    }
    buf.close();
    // 上限保护：ctl 是“一行一条命令”的文本协议，几 MB 的图片 base64 之后会变成一条超长行。
    // 12MB 的 PNG 已经远超“截图/素材图”的实际需要，再大不如用户自己选文件，
    // 所以直接拒掉并说清楚原因，而不是让设备端去 readLine 一个 16MB 的字符串。
    constexpr int kMaxPngBytes = 12 * 1024 * 1024;
    if (png.size() > kMaxPngBytes) {
        toastStatus(QStringLiteral("剪贴板图片太大（%1 MB，上限 %2 MB），未发送")
                            .arg(png.size() / (1024 * 1024))
                            .arg(kMaxPngBytes / (1024 * 1024)),
                    5000);
        qWarning().noquote() << QStringLiteral("guest Ctrl+V 图片过大 win=%1 png=%2B")
                                    .arg(m_winId).arg(png.size());
        return true;                   // 同上：是图片（只是太大），拦掉按键
    }
    if (!m_session) return true;
    m_session->pushImage(m_winId, png);
    toastStatus(QStringLiteral("剪贴板图片 %1×%2 → 正在发给手机相册…")
                        .arg(img.width())
                        .arg(img.height()),
                4000);
    qInfo().noquote() << QStringLiteral("guest Ctrl+V 图片 win=%1 %2x%3 png=%4B")
                                 .arg(m_winId)
                                 .arg(img.width())
                                 .arg(img.height())
                                 .arg(png.size());
    return true;
}

// 拦截开关：默认开；ANDRODESK_PASTE_IMG_INTERCEPT=0 回到“发图但照旧转发”的老行为
bool GuestWindow::interceptDisabled() {
    const QByteArray v = qgetenv("ANDRODESK_PASTE_IMG_INTERCEPT");
    return !v.isEmpty() && v == "0";
}

// 失焦时清掉“待吞掉的抬起”标记：用户可能按了 Ctrl+V 之后立刻切窗口，
// 那时抬起不会再来，标志留着会把下一次单独的 V 抬起吞掉（表现为“V 键偶尔失灵”）。
void GuestWindow::focusOutEvent(QFocusEvent *e) {
    m_swallowVUp = false;
    QWidget::focusOutEvent(e);
}

void GuestWindow::keyReleaseEvent(QKeyEvent *e) {
    // 松开 Ctrl：当前滚轮捏合立即收尾，且下次滚轮重新从"短边/4"起手（不跨 Ctrl 会话沿用间距）
    if (e->key() == Qt::Key_Control && !e->isAutoRepeat()) wheelPinchResetForNewCtrl();
    // 抬起要和刚才被拦掉的按下配对吞掉：否则 App 收到一个孤立的 keyUp（多数 App 无害，
    // 但个别输入框会因此闪一下/丢焦点）。
    if (m_swallowVUp && e->key() == Qt::Key_V && !e->isAutoRepeat()) {
        m_swallowVUp = false;
        e->accept();
        return;
    }
    // 自动重复在 X11/Qt 上是"release+press"一对：真把它们都转发下去，
    // 设备侧看到的就是按键每 30ms 松一次，长按就失效了。所以重复的 release 一律丢。
    if (e->isAutoRepeat()) return;
    if (inputReady()) {
        int meta = 0;
        const int code = qtKeyToAndroid(e->key(), e->text(), &meta);
        if (code) {
            m_keyRepeat = 0;
            m_session->key(m_winId, 1, code, meta, 0);
            return;
        }
    }
    QWidget::keyReleaseEvent(e);
}

// 本机输入法组字完成 → 把文本送进 guest（设备侧按 KeyCharacterMap 转成按键序列）。
// 注意 CJK 字符在 KeyCharacterMap.VIRTUAL_KEYBOARD 里通常没有映射，服务端会回 ERR；
// 那种情况要靠设备侧输入法（我们的显示策略是 LOCAL，候选条在窗口里能看见）。
void GuestWindow::inputMethodEvent(QInputMethodEvent *e) {
    const QString commit = e->commitString();
    if (!commit.isEmpty() && inputReady()) {
        m_session->text(m_winId, commit);
        qInfo().noquote() << QStringLiteral("guest 文本注入 win=%1 len=%2 %3")
                                     .arg(m_winId).arg(commit.size()).arg(commit.left(20));
    }
    e->accept();
}

QVariant GuestWindow::inputMethodQuery(Qt::InputMethodQuery q) const {
    switch (q) {
    case Qt::ImEnabled:
        return true;
    case Qt::ImCursorRectangle: {
        // 没有真正的光标概念：把候选窗放到内容区左上角，别飘到屏幕外
        const QRectF s = contentSlot();
        return QRectF(s.left() + 12, s.top() + 12, 2, 18);
    }
    case Qt::ImHints:
        return int(Qt::ImhNoPredictiveText);
    default:
        return QWidget::inputMethodQuery(q);
    }
}

// 位置/大小/最大化 → 落盘（400ms 去抖；拖动结束时自然只写一次）
void GuestWindow::saveGeometrySoon() {
    if (m_geoFrozen) return;
    if (!m_geomSaveTimer) {
        m_geomSaveTimer = new QTimer(this);
        m_geomSaveTimer->setSingleShot(true);
        m_geomSaveTimer->setInterval(400);
        connect(m_geomSaveTimer, &QTimer::timeout, this, [this] { saveGeometryNow(); });
    }
    m_geomSaveTimer->start();
}

void GuestWindow::saveGeometryNow() {
    if (m_geoFrozen) return;
    if (m_suspended) return;                       // 挂起态的位置没有意义（窗口都不可见）
    const QString base = QStringLiteral("profile/%1/%2@%3")
                             .arg(m_app.deviceSerial, m_app.pkg)
                             .arg(m_app.userId);
    const bool maxed = (windowState() & Qt::WindowMaximized) != 0;
    // 走 ProfileStore（带跨进程锁）：窗口几何是**每个子进程各自写**的，
    // 以前用裸 QSettings 整文件读-改-写，会和控制进程写档案时互相覆盖
    // （典型现象：锁定分辨率/画质这些设置设了又“自己变回去”）。
    QHash<QString, QVariant> kv;
    kv.insert(base + QStringLiteral("/max"), maxed);
    if (!maxed) {
        // 存的是**普通态**的矩形：最大化时 geometry() 是屏幕大小，存下来再还原就没有"窗口化"尺寸了
        const QRect g = geometry();
        kv.insert(base + QStringLiteral("/geom_x"), g.x());
        kv.insert(base + QStringLiteral("/geom_y"), g.y());
        kv.insert(base + QStringLiteral("/geom_w"), g.width());
        kv.insert(base + QStringLiteral("/geom_h"), g.height());
    }
    ad::ps::setValues(kv);
}

void GuestWindow::moveEvent(QMoveEvent *e) {
    QWidget::moveEvent(e);
    saveGeometrySoon();
}

void GuestWindow::changeEvent(QEvent *e) {
    QWidget::changeEvent(e);
    if (e->type() == QEvent::WindowStateChange) saveGeometrySoon();
}

// 开窗时把上次的位置/大小/最大化还回去。必须在 show() **之前**调用，
// 否则用户会看到窗口先出现在默认位置再跳过去。
void GuestWindow::restoreSavedGeometry() {
    QSettings ps(QStringLiteral("androdesk"), QStringLiteral("profiles"));
    const QString base = QStringLiteral("profile/%1/%2@%3")
                             .arg(m_app.deviceSerial, m_app.pkg)
                             .arg(m_app.userId);
    const int x = ps.value(base + QStringLiteral("/geom_x"), INT_MIN).toInt();
    const int y = ps.value(base + QStringLiteral("/geom_y"), INT_MIN).toInt();
    const int w = ps.value(base + QStringLiteral("/geom_w"), 0).toInt();
    const int h = ps.value(base + QStringLiteral("/geom_h"), 0).toInt();
    const bool maxed = ps.value(base + QStringLiteral("/max"), false).toBool();
    if (w > 0 && h > 0 && x != INT_MIN && y != INT_MIN) {
        QRect g(x, y, w, h);
        // 屏幕布局变过（拔了副屏/换了分辨率）：夹回可用区，别把窗口还原到看不见的地方
        QScreen *scr = QGuiApplication::primaryScreen();
        if (scr) {
            const QRect avail = scr->availableGeometry();
            if (!avail.intersects(g)) g.moveTopLeft(avail.topLeft() + QPoint(60, 60));
            if (g.width() > avail.width()) g.setWidth(avail.width());
            if (g.height() > avail.height()) g.setHeight(avail.height());
            if (g.right() > avail.right()) g.moveRight(avail.right());
            if (g.bottom() > avail.bottom()) g.moveBottom(avail.bottom());
            if (g.left() < avail.left()) g.moveLeft(avail.left());
            if (g.top() < avail.top()) g.moveTop(avail.top());
        }
        // 还原几何会触发 resizeEvent → 150ms 后 contentGeometryChanged → 重算 VD 分辨率。
        // 那正是"拖窗口改分辨率"的正常语义（VD = 槽位/缩放），所以这里不动它。
        setGeometry(g);
        qInfo().noquote() << QStringLiteral("恢复窗口状态 win=%1 geom=%2,%3 %4x%5 max=%6")
                                 .arg(m_winId).arg(g.x()).arg(g.y()).arg(g.width())
                                 .arg(g.height()).arg(maxed ? 1 : 0);
    } else {
        qInfo().noquote() << QStringLiteral("无窗口状态存档 win=%1（用默认位置/大小）").arg(m_winId);
    }
    if (maxed) showMaximized();
}

void GuestWindow::closeEvent(QCloseEvent *e) {
    // ★ 关闭 = 挂起：不杀进程、不释放虚拟屏，只是窗口不见 + 设备侧降帧丢帧。
    //   再从开始菜单点同一个 App 会秒回画面（不重建屏、不再次 am start）。
    // 关窗前先把位置/大小存下来（这是"下次打开还在原处"的唯一机会：关窗后进程就退了）
    saveGeometryNow();
    suspendRemote();
    e->ignore();
}

} // namespace ad
