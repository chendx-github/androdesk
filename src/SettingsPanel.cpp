#include "SettingsPanel.h"

#include "DeviceSession.h"
#include "GuestWindow.h"

#include <QDateTime>
#include <QFontMetricsF>
#include <QGuiApplication>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QScreen>
#include <QSettings>
#include <QTimer>

#include <algorithm>
#include <cmath>

namespace ad {

namespace {
// 尺寸全部按"能放下四个组"重新缩了一遍；只在这里定义，绘制/命中共用
constexpr double kPad = 9.0;          // 面板内边距
constexpr double kHeaderH = 24.0;
constexpr double kLineH = 12.0;       // 状态行
constexpr double kSectionH = 14.0;    // 组表头
constexpr double kChipH = 21.0;       // chip 高度
constexpr double kActH = 23.0;        // 按钮高度
constexpr double kGap = 5.0;
constexpr double kPanelW = 248.0;
// 组下标：顺序即渲染顺序（画面 / 显示 / 输入 / 操作）
enum Group { GScreen = 0, GDisplay = 1, GInput = 2, GActions = 3, GCount = 4 };
// 默认收起状态就是"只为显示/操作两组记上 1"，也就是默认只展开画面+输入
constexpr int kCollapsedDefault = (1 << GDisplay) | (1 << GActions);

const char *sectionName(int g) {
    switch (g) {
    case GScreen: return "画面";
    case GDisplay: return "显示";
    case GInput: return "输入";
    case GActions: return "操作";
    default: return "";
    }
}

const int kDpiPresets[] = {120, 160, 213, 240, 320, 480};
// 常见分辨率（从 MacDesk 的 ScreenProfile.PRESETS 移植）。
// 顺序 = 竖屏手机 → **常规横屏** → 平板/本机。
// 横屏那一段是必需的：桌面类/浏览器/游戏/视频 App 的布局都按横屏写，
// 把它们塞进一块竖屏虚拟屏只会得到一条居中窄带，必须直接给一块宽>高的屏。
// dpi 一并给：否则比例对了、逻辑尺寸（dp）却是「300dp」这种怪值，字要么巨大要么发糊。
struct Res {
    int w, h, dpi;
};
const Res kResPresets[] = {
    {1080, 1920, 320},   // 默认：5.4" 手机 540×960dp
    {720, 1280, 240},    // 小屏手机 480×853dp
    {1080, 2400, 420},   // 长屏手机 411×914dp
    {1440, 2560, 560},   // 高分手机
    // ---- 常规横屏 ----
    {1920, 1080, 320},   // 16:9（960×540dp）最通用
    {1280, 720, 240},    // 720p（853×480dp）省内存
    {2400, 1080, 420},   // 20:9 长条（914×411dp）手机横过来
    {1920, 1200, 320},   // 16:10（960×600dp）桌面感
    {2560, 1440, 480},   // 2K 16:9
    {1280, 800, 240},    // 16:10 小
    // ---- 平板 / 本机 ----
    {2412, 1080, 480},   // 本机 1:1（横屏桌面）
    {2048, 1536, 320},   // 平板 4:3（1024×768dp）
};

// 常见比例：选一个比例，**高度沿用当前虚拟屏**，宽 = 高 × 比例（偶数化）。
// 为什么除了分辨率还要给比例：「想要 16:10 但不知道填多少像素」是常态，
// 尤其在锁定了分辨率、不能靠拖窗口推分辨率的模式里。
struct Ratio {
    const char *name;
    double r;
};
const Ratio kRatioPresets[] = {
    {"16:9", 16.0 / 9.0},  {"16:10", 16.0 / 10.0}, {"4:3", 4.0 / 3.0},
    {"3:4", 3.0 / 4.0},    {"21:9", 21.0 / 9.0},   {"1:1", 1.0},
};

// 比例名（预设表里找不到就现算一个近似值，仅用于展示）
QString ratioName(double r) {
    if (r <= 0) return QStringLiteral("—");
    for (const Ratio &p : kRatioPresets) {
        if (std::abs(r - p.r) <= 0.01 * p.r) return QString::fromLatin1(p.name);
    }
    const double cand[][2] = {{16, 9}, {16, 10}, {4, 3}, {3, 4}, {21, 9}, {20, 9},
                              {9, 16}, {10, 16}, {9, 21}, {1, 1}};
    double bd = 1e9, bw = 0, bh = 0;
    for (const auto &c : cand) {
        const double d = std::abs(r - c[0] / c[1]);
        if (d < bd) {
            bd = d;
            bw = c[0];
            bh = c[1];
        }
    }
    if (bd > 0.06 * r) return QStringLiteral("%1:1").arg(r, 0, 'f', 2);
    return QStringLiteral("%1:%2").arg(bw).arg(bh);
}

// 缩放比例：1 虚拟屏像素 = 多少屏幕像素（100% = 1:1）
const double kZoomPresets[] = {50, 75, 100, 125, 150, 200};
// 滑条范围/步进：dpi 96..640（10）、缩放 25..400%（5）
constexpr int kDpiMin = 96, kDpiMax = 640, kDpiStep = 10;
constexpr int kZoomMin = 25, kZoomMax = 400, kZoomStep = 5;
} // namespace

SettingsPanel::SettingsPanel(QObject *parent) : QWidget(nullptr) {
    Q_UNUSED(parent);
    setWindowFlags(Qt::Tool | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint);
    setAttribute(Qt::WA_TranslucentBackground, true);
    setAttribute(Qt::WA_DeleteOnClose, false);
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    setWindowTitle(QStringLiteral("androdesk 设置"));

    // 折叠状态跨进程记住：每次弹面板都重新折一遍太烦
    m_collapsed = QSettings(QStringLiteral("androdesk"), QStringLiteral("app"))
                      .value(QStringLiteral("panel_collapsed"), kCollapsedDefault)
                      .toInt()
                  & 0xF;

    m_tick = new QTimer(this);
    m_tick->setInterval(500);
    connect(m_tick, &QTimer::timeout, this, [this] {
        if (isVisible()) update();
    });
}

bool SettingsPanel::folded(int group) const {
    return (m_collapsed & (1 << group)) != 0;
}

// 唯一高度来源：按当前宽度重排一次，取所有命中矩形最靠下的 bottom。
// 收起的组根本不往 m_items 里塞内容项，所以这里天然算对（不必再维护手写公式）。
void SettingsPanel::fitToContent() {
    relayout();
    double need = m_statusRect.bottom();
    for (const Item &it : m_items) need = std::max(need, it.r.bottom());
    // 底部留白要比内边距再宽一点：最后一组往往是**收起状态的组标题**（14dp 的细行），
    // 只留 kPad 会让它像贴在圆角边上（截图复核时确认过这点）。
    need += m_ui.dp(kPad) * 1.6;
    const int wantW = int(std::ceil(m_ui.dp(kPanelW)));
    const int wantH = int(std::ceil(need));
    if (width() == wantW && height() == wantH) return;
    const QSize before = size();
    resize(wantW, wantH);
    // 宽度可能刚被定下来（openNear 首次打开就是从任意宽度来的）→ 再排一次，矩形才对应新宽
    relayout();
    qInfo().noquote() << QStringLiteral("设置面板 尺寸 %1x%2 → %3x%4")
                             .arg(before.width()).arg(before.height())
                             .arg(wantW).arg(wantH);
    qInfo().noquote() << QStringLiteral("设置面板 分组高度 画面=%1 显示=%2 输入=%3 操作=%4")
                             .arg(int(std::ceil(m_groupH[GScreen])))
                             .arg(int(std::ceil(m_groupH[GDisplay])))
                             .arg(int(std::ceil(m_groupH[GInput])))
                             .arg(int(std::ceil(m_groupH[GActions])));
}

void SettingsPanel::bind(GuestWindow *w, int dpi, int quality, int orient, bool strict) {
    m_win = w;
    m_dpi = dpi;
    // 档案回填：画质/方向/锁定分辨率都是档案里的值，不读回就会「看着没记住」
    m_quality = qBound(0, quality, 2);
    m_orient = (orient == 0 || orient == 1) ? orient : -1;
    m_strict = strict;
    relayout();
    update();
}

void SettingsPanel::openNear(const QRect &anchor) {
    // 先把宽度定下来（relayout 只依赖宽、不依赖高），再让 fitToContent 算高度，
    // 这样第一次打开就是对的尺寸（以前先 resize(preferredSize) 再 fit 的写法会闪一下）。
    resize(int(std::ceil(m_ui.dp(kPanelW))), height());
    fitToContent();
    QScreen *scr = QGuiApplication::primaryScreen();
    const QRect avail = scr ? scr->availableGeometry() : QRect(0, 0, 1920, 1080);
    int x = anchor.right() + int(m_ui.dp(10));
    if (x + width() > avail.right()) x = anchor.left() - width() - int(m_ui.dp(10));
    if (x < avail.left()) x = qMax(avail.left(), avail.right() - width());
    int y = anchor.top();
    if (y + height() > avail.bottom()) y = qMax(avail.top(), avail.bottom() - height());
    move(x, y);
    show();
    raise();
    activateWindow();
    setFocus();
    m_tick->start();
    qInfo().noquote() << QStringLiteral("设置面板 open pos=%1,%2 win=%3 dpi=%4")
                             .arg(x).arg(y).arg(m_win ? m_win->winId() : -1).arg(m_dpi);
}

void SettingsPanel::closePanel(const char *why) {
    if (!isVisible()) return;
    m_tick->stop();
    hide();
    qInfo().noquote() << QStringLiteral("设置面板 close reason=%1").arg(QLatin1String(why));
    emit closed();
}

// 所有命中矩形在这里一次算完；paintEvent 只按 m_items 的顺序画。
// 收起的组只留表头一行（内容项不进 m_items），fitToContent 因此天然算对高度。
void SettingsPanel::relayout() {
    m_items.clear();
    const double pad = m_ui.dp(kPad);
    const double w = width() - pad * 2;
    const double gap = m_ui.dp(kGap);
    const double chipH = m_ui.dp(kChipH);
    const double actH = m_ui.dp(kActH);
    double y = pad;

    m_titleRect = QRectF(pad, y, w, m_ui.dp(kHeaderH));
    m_closeRect = QRectF(m_titleRect.right() - m_ui.dp(kHeaderH), y, m_ui.dp(kHeaderH),
                         m_ui.dp(kHeaderH));
    m_items.append({m_closeRect, KClose, 0});
    y += m_ui.dp(kHeaderH);

    // 状态两行（面板变窄，原来的三行会溢出）
    m_statusRect = QRectF(pad, y, w, m_ui.dp(kLineH) * 2.0);
    y += m_ui.dp(kLineH) * 2.0 + gap;

    // 组表头：整行可点，value = 组下标（paintEvent 按 folded() 画 ▾/▸）
    auto header = [&](int g) {
        m_items.append({QRectF(pad, y, w, m_ui.dp(kSectionH)), KSection, g});
        y += m_ui.dp(kSectionH);
    };
    auto finishGroup = [&](int g, double top) {
        m_groupH[g] = y - top;
        y += gap;                   // 组间留白
    };

    // ---- 画面：分辨率下拉 / 1:1 / 密度滑条 / 常用密度 / 缩放滑条 / 常用缩放 ----
    {
        const double top = y;
        header(GScreen);
        if (!folded(GScreen)) {
            m_items.append({QRectF(pad, y, w, chipH), KDropRes, 0});
            y += chipH + gap * 0.5;
            if (m_openDrop == KDropRes) {
                for (int i = 0; i < int(sizeof(kResPresets) / sizeof(kResPresets[0])); ++i) {
                    m_items.append({QRectF(pad + m_ui.dp(8), y, w - m_ui.dp(8), chipH), KResItem, i});
                    y += chipH + gap * 0.5;
                }
            }
            m_items.append({QRectF(pad, y, w, chipH), KOneToOne, 0});
            y += chipH + gap * 0.5;

            // 常见比例：两行 × 3 枚（与「显示」组的画质行同宽，否则第三枚会跑出面板右边）
            {
                const double cw3 = (w - gap * 2) / 3.0;
                for (int i = 0; i < int(sizeof(kRatioPresets) / sizeof(kRatioPresets[0])); ++i) {
                    const int row = i / 3, col = i % 3;
                    m_items.append({QRectF(pad + col * (cw3 + gap), y + row * (chipH + gap * 0.5),
                                           cw3, chipH), KRatio, i});
                }
                y += 2 * chipH + gap * 0.5;
            }

            m_items.append({QRectF(pad, y, w, chipH), KSliderDpi, 0});
            y += chipH + gap * 0.5;
            m_items.append({QRectF(pad, y, w, chipH), KDropDpi, 0});
            y += chipH + gap * 0.5;
            if (m_openDrop == KDropDpi) {
                for (int i = 0; i < int(sizeof(kDpiPresets) / sizeof(kDpiPresets[0])); ++i) {
                    m_items.append({QRectF(pad + m_ui.dp(8), y, w - m_ui.dp(8), chipH), KDpiItem, i});
                    y += chipH + gap * 0.5;
                }
            }

            m_items.append({QRectF(pad, y, w, chipH), KSliderZoom, 0});
            y += chipH + gap * 0.5;
            m_items.append({QRectF(pad, y, w, chipH), KDropZoom, 0});
            y += chipH + gap * 0.5;
            if (m_openDrop == KDropZoom) {
                for (int i = 0; i < int(sizeof(kZoomPresets) / sizeof(kZoomPresets[0])); ++i) {
                    m_items.append({QRectF(pad + m_ui.dp(8), y, w - m_ui.dp(8), chipH), KZoomItem, i});
                    y += chipH + gap * 0.5;
                }
            }
            y -= gap * 0.5;         // 去掉末行的半格，组底边贴最后一行
        }
        finishGroup(GScreen, top);
    }

    // ---- 显示：适应/铺满、方向、画质 ----
    {
        const double top = y;
        header(GDisplay);
        if (!folded(GDisplay)) {
            const double cw = (w - gap) / 2.0;
            m_items.append({QRectF(pad, y, cw, chipH), KCover, 0});
            m_items.append({QRectF(pad + cw + gap, y, cw, chipH), KCover, 1});
            y += chipH + gap * 0.5;
    // 分辨率固定方式（从 MacDesk 移植）：跟随窗口 = 拖窗口改 VD 分辨率；
            // 锁定分辨率 = VD 恒为档案 W×H×dpi，窗口只决定显示缩放（可能黑边/裁切）。
            // 文案与 MacDesk 一致（那边是 Row.toggle("锁定分辨率")），别再叫"锁定窗口" —— 它锁的是分辨率，不是窗口。
            m_items.append({QRectF(pad, y, cw, chipH), KStrict, 0});
            m_items.append({QRectF(pad + cw + gap, y, cw, chipH), KStrict, 1});
            y += chipH + gap * 0.5;
            // 方向三档（照 MacDesk）：自动（跟随 App）/ 竖屏 / 横屏
            {
                const double cw3r = (w - gap * 2) / 3.0;
                for (int i = 0; i < 3; ++i)
                    m_items.append({QRectF(pad + i * (cw3r + gap), y, cw3r, chipH), KOrient, i});
                y += chipH + gap * 0.5;
            }
            const double cw3 = (w - gap * 2) / 3.0;
            for (int i = 0; i < 3; ++i)
                m_items.append({QRectF(pad + i * (cw3 + gap), y, cw3, chipH), KQuality, i});
            y += chipH;
        }
        finishGroup(GDisplay, top);
    }

    // ---- 输入：鼠标三档（触摸/注入鼠标/真鼠标）+ 键盘两档 + 右键两档（返回/穿透）----
    // 几何按同一个 (w-2gap)/3 算，否则第三枚会跑出面板右边。
    {
        const double top = y;
        header(GInput);
        if (!folded(GInput)) {
            const double cw3 = (w - gap * 2) / 3.0;
            for (int i = 0; i < 3; ++i)
                m_items.append({QRectF(pad + i * (cw3 + gap), y, cw3, chipH), KInput, i});
            y += chipH + gap * 0.5;
            // 键盘单独一行：真键盘 = 设备侧 uhid（系统当成外接键盘，输入法进硬件键盘模式）；
            // 注入 = 老路子（SOURCE_KEYBOARD）。按 App 选，因为两者的输入法行为不同。
            const double cw = (w - gap) / 2.0;
            m_items.append({QRectF(pad, y, cw, chipH), KKey, 0});
            m_items.append({QRectF(pad + cw + gap, y, cw, chipH), KKey, 1});
            y += chipH + gap * 0.5;
            // 右键行为：返回 = 当导航键（KEYCODE_BACK），穿透 = 把真实右键发给 App。
            m_items.append({QRectF(pad, y, cw, chipH), KRight, 0});
            m_items.append({QRectF(pad + cw + gap, y, cw, chipH), KRight, 1});
            y += chipH;
        }
        finishGroup(GInput, top);
    }

    // ---- 操作（2 + 2 + 1）----
    {
        const double top = y;
        header(GActions);
        if (!folded(GActions)) {
            const double bw = (w - gap) / 2.0;
            m_items.append({QRectF(pad, y, bw, actH), KAction, ActFullscreen});
            m_items.append({QRectF(pad + bw + gap, y, bw, actH), KAction, ActMinimize});
            y += actH + gap * 0.5;
            m_items.append({QRectF(pad, y, bw, actH), KAction, ActSuspend});
            m_items.append({QRectF(pad + bw + gap, y, bw, actH), KAction, ActRelaunch});
            y += actH + gap * 0.5;
            m_items.append({QRectF(pad, y, w, actH), KAction, ActStopApp});
            y += actH;
        }
        finishGroup(GActions, top);
    }
}

void SettingsPanel::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    const QRectF r = rect().adjusted(0.5, 0.5, -0.5, -0.5);
    const double rad = m_ui.dp(10);

    if (m_items.isEmpty()) relayout();

    m_ui.softShadow(p, r, rad, 10, 4, 12);
    QPainterPath clip;
    clip.addRoundedRect(r, rad, rad);
    p.save();
    p.setClipPath(clip);
    m_ui.vGradient(p, r, QColor(0x1E, 0x20, 0x28, 0xF2), QColor(0x14, 0x15, 0x1A, 0xF2));

    const double pad = m_ui.dp(kPad);
    if (m_win) {
        const QIcon icon = m_win->windowIcon();
        const double is = m_ui.dp(18);
        if (!icon.isNull())
            icon.paint(&p, QRect(int(m_titleRect.left()), int(m_titleRect.center().y() - is / 2),
                                 int(is), int(is)));
        m_ui.label(p, m_win->windowTitle(), m_titleRect.left() + is + m_ui.dp(8),
                   m_titleRect.center().y() + m_ui.dp(3.6), 11.0, QColor(0xED, 0xED, 0xF2), true);
    }
    m_ui.label(p, QStringLiteral("✕"), m_closeRect.center().x(),
               m_closeRect.center().y() + m_ui.dp(4), 11.0,
               m_hover >= 0 && m_items.value(m_hover).kind == KClose ? QColor(0xFF, 0x8A, 0x80)
                                                                   : QColor(0x88, 0x8A, 0x94),
               false, Qt::AlignHCenter);

    // 状态两行（面板窄了，三行会溢出）
    double y = m_statusRect.top();
    int fw = 0, fh = 0;
    double fps = 0;
    if (m_win && m_win->session() && m_win->winId() >= 0) {
        DeviceSession *s = m_win->session();
        fw = s->frameWidth(m_win->winId());
        fh = s->frameHeight(m_win->winId());
        fps = s->frameFps(m_win->winId());
    }
    auto line = [&](const QString &k, const QString &v) {
        m_ui.label(p, k, pad, y + m_ui.dp(10), 8.4, QColor(0x7C, 0x82, 0x90));
        m_ui.mono(p, v, width() - pad, y + m_ui.dp(10), 8.4, QColor(0xC9, 0xCF, 0xDB),
                  Qt::AlignRight);
        y += m_ui.dp(kLineH);
    };
    line(QStringLiteral("虚拟屏"), fw > 0 ? QStringLiteral("%1×%2 @%3dpi").arg(fw).arg(fh).arg(m_dpi)
                                        : QStringLiteral("等待画面…"));
    line(QStringLiteral("状态"),
         QStringLiteral("%1fps · %2 · %3 · %4%")
             .arg(fps, 0, 'f', 1)
             .arg(m_win && m_win->cover() ? QStringLiteral("铺满") : QStringLiteral("适应"))
             .arg(m_win ? mouseModeLabel(m_win->mouseMode()) : QStringLiteral("触摸"))
             .arg(m_win ? int(std::lround(m_win->zoomPercent())) : 100));

    // 组表头：一行浅灰小字 + ▾（展开）/ ▸（收起）；悬停给一层淡底，提示可点
    for (int i = 0; i < m_items.size(); ++i) {
        const Item &it = m_items.at(i);
        if (it.kind != KSection) continue;
        const bool open = !folded(it.value);
        if (i == m_hover) m_ui.roundRect(p, it.r, m_ui.dp(4), QColor(255, 255, 255, 0x10));
        m_ui.label(p,
                   QStringLiteral("%1 %2")
                       .arg(open ? QStringLiteral("\u25be") : QStringLiteral("\u25b8"),
                            QString::fromUtf8(sectionName(it.value))),
                   it.r.left(), it.r.center().y() + m_ui.dp(3), 8.2,
                   i == m_hover ? QColor(0xC9, 0xCF, 0xDB) : QColor(0x7C, 0x82, 0x90));
    }

    // chips / 按钮
    for (int i = 0; i < m_items.size(); ++i) {
        const Item &it = m_items.at(i);
        if (it.kind == KClose) continue;
        // 滑条 / 下拉头 / 展开项 / 组表头有各自画法，跳过通用 chip 画法
        if (it.kind == KSection || it.kind == KSliderDpi || it.kind == KSliderZoom
            || it.kind == KDropRes || it.kind == KDropDpi || it.kind == KDropZoom
            || it.kind == KResItem || it.kind == KDpiItem || it.kind == KZoomItem) {
            continue;
        }
        const bool hover = (i == m_hover);
        bool active = false;
        QString text;
        if (it.kind == KDpi) {
            active = it.value == m_dpi;
            text = QString::number(it.value);
        } else if (it.kind == KCover) {
            active = m_win && m_win->cover() == (it.value != 0);
            text = it.value ? QStringLiteral("铺满") : QStringLiteral("适应");
        } else if (it.kind == KKey) {
            active = m_win && m_win->keyUhid() == (it.value == 0);
            text = it.value ? QStringLiteral("注入") : QStringLiteral("真键盘");
        } else if (it.kind == KInput) {
            active = m_win && int(m_win->mouseMode()) == it.value;
            text = it.value == 0 ? QStringLiteral("触摸")
                 : (it.value == 1 ? QStringLiteral("注入鼠标") : QStringLiteral("真鼠标"));
        } else if (it.kind == KRight) {
            active = m_win && int(m_win->rightClick()) == it.value;
            text = it.value ? QStringLiteral("穿透") : QStringLiteral("返回");
        } else if (it.kind == KStrict) {
            // 状态以**档案里的值**为准（bind 传进来），不再只靠读窗口对象：
            // 这样即使窗口内那一份没同步到，“锁定分辨率”开着就是开着。
            const bool on = it.value != 0;
            active = m_strict == on;
            text = on ? QStringLiteral("锁定分辨率") : QStringLiteral("跟随窗口");
        } else if (it.kind == KRatio) {
            const Ratio &rp = kRatioPresets[it.value];
            text = QString::fromLatin1(rp.name);
            // 当前 VD 比例与这枚预设差 ≤1% 就算选中（取整/偶数化会差几像素）
            const int rw = (m_win && m_win->session()) ? m_win->session()->frameWidth(m_win->winId()) : 0;
            const int rh = (m_win && m_win->session()) ? m_win->session()->frameHeight(m_win->winId()) : 0;
            const double cur = (rw > 0 && rh > 0) ? double(rw) / double(rh) : 0.0;
            active = cur > 0 && std::abs(cur - rp.r) <= 0.01 * rp.r;
        } else if (it.kind == KStepDpi) {
            text = it.value > 0 ? QStringLiteral("+") : QStringLiteral("−");
            active = false;
        } else if (it.kind == KStepZoom) {
            text = it.value > 0 ? QStringLiteral("+") : QStringLiteral("−");
            active = false;
        } else if (it.kind == KQuality) {
            text = it.value == 0 ? QStringLiteral("省流") :
                   (it.value == 1 ? QStringLiteral("标准") : QStringLiteral("高清"));
            active = m_quality == it.value;
        } else if (it.kind == KOrient) {
            // 三档（照 MacDesk）：0=自动（-1） 1=竖屏(0) 2=横屏(1)。
            // 档案里没存过就是 -1 = 自动，所以默认高亮第一枚。
            text = it.value == 0 ? QStringLiteral("自动")
                                 : (it.value == 1 ? QStringLiteral("竖屏") : QStringLiteral("横屏"));
            const int want = it.value == 0 ? -1 : (it.value == 1 ? 0 : 1);
            active = (m_orient == want);
        } else if (it.kind == KOneToOne) {
            text = QStringLiteral("1:1 内容像素");
            active = false;
        } else if (it.kind == KZoom) {
            const double want = kZoomPresets[it.value];
            const double cur = m_win ? m_win->zoomPercent() : 100.0;
            active = std::abs(cur - want) < 1.0;
            text = QStringLiteral("%1%").arg(int(want));
        } else if (it.kind == KRes) {
            const Res &rp = kResPresets[it.value];
            active = (fw == rp.w && fh == rp.h);
            text = QStringLiteral("%1×%2").arg(rp.w).arg(rp.h);
        } else if (it.kind == KAction) {
            switch (it.value) {
            case ActFullscreen:
                text = (m_win && (m_win->windowState() & Qt::WindowMaximized))
                           ? QStringLiteral("还原") : QStringLiteral("最大化");
                break;
            case ActMinimize: text = QStringLiteral("最小化"); break;
            case ActSuspend: text = QStringLiteral("挂起（关闭）"); break;
            case ActRelaunch: text = QStringLiteral("重启 App"); break;
            case ActStopApp: text = QStringLiteral("停止 App（结束进程）"); break;
            default: break;
            }
        }

        const QColor bg = active ? QColor(0x2D, 0x6C, 0xDF, 0xE6)
                                 : QColor(255, 255, 255, hover ? 0x28 : 0x14);
        const double rad2 = (it.kind == KAction) ? m_ui.dp(6) : it.r.height() / 2;
        m_ui.roundRect(p, it.r, rad2, bg);
        if (active) {
            p.setBrush(Qt::NoBrush);
            p.setPen(QPen(QColor(0x7E, 0xAE, 0xFF, 0xCC), 1));
            p.drawRoundedRect(it.r.adjusted(0.5, 0.5, -0.5, -0.5), rad2, rad2);
        }
        const QColor fg = active ? QColor(0xFF, 0xFF, 0xFF)
                                 : (it.kind == KAction && it.value == ActStopApp
                                        ? QColor(0xFF, 0xB4, 0xAB)
                                        : QColor(0xDD, 0xE2, 0xEA));
        const double fs = (it.kind == KAction) ? 8.8 : 8.6;
        m_ui.label(p, text, it.r.center().x(), it.r.center().y() + m_ui.dp(3.4), fs, fg, active,
                   Qt::AlignHCenter);
    }
    // ---------------- 滑条 / 下拉 / 展开项 ----------------
    const double bh = m_ui.dp(kChipH);
    auto drawSlider = [&](const Item &it, double frac, const QString &text) {
        const QRectF row = it.r;
        m_ui.roundRect(p, row, m_ui.dp(6), QColor(255, 255, 255, 0x10));
        double x0 = 0, x1 = 0;
        sliderTrack(it, &x0, &x1);
        const double cy = row.center().y();
        const double th = std::max(2.0, m_ui.dp(3));
        // 轨道
        m_ui.roundRect(p, QRectF(x0, cy - th / 2, std::max(1.0, x1 - x0), th), th / 2,
                       QColor(255, 255, 255, 0x22));
        // 已选部分
        m_ui.roundRect(p, QRectF(x0, cy - th / 2, std::max(1.0, (x1 - x0) * frac), th), th / 2,
                       QColor(0x4C, 0x8D, 0xFF, 0xE6));
        // 旋钮
        p.setBrush(QColor(0xFF, 0xFF, 0xFF));
        p.setPen(Qt::NoPen);
        p.drawEllipse(QPointF(x0 + (x1 - x0) * frac, cy), m_ui.dp(6.5), m_ui.dp(6.5));
        p.setBrush(Qt::NoBrush);
        // 右侧数值
        m_ui.mono(p, text, row.right() - m_ui.dp(9), cy + m_ui.dp(3.4), 8.8,
                  QColor(0xDD, 0xE2, 0xEA), Qt::AlignRight);
    };
    int hoverIdx = m_hover;
    auto drawDrop = [&](int idx, const Item &it, const QString &label, const QString &value,
                        bool open) {
        const bool hover = (idx == hoverIdx);
        m_ui.roundRect(p, it.r, m_ui.dp(6),
                       open ? QColor(0x2D, 0x6C, 0xDF, 0xC0)
                            : QColor(255, 255, 255, hover ? 0x28 : 0x14));
        m_ui.label(p, label, it.r.left() + m_ui.dp(9), it.r.center().y() + m_ui.dp(3.4), 8.6,
                   QColor(0x9A, 0xA2, 0xB0));
        m_ui.mono(p, value + QStringLiteral("  ▾"), it.r.right() - m_ui.dp(9),
                  it.r.center().y() + m_ui.dp(3.4), 8.8, QColor(0xDD, 0xE2, 0xEA),
                  Qt::AlignRight);
    };

    const int fwNow = (m_win && m_win->session()) ? m_win->session()->frameWidth(m_win->winId()) : 0;
    const int fhNow = (m_win && m_win->session()) ? m_win->session()->frameHeight(m_win->winId()) : 0;
    const double curZoom = m_win ? m_win->zoomPercent() : 100.0;
    const int curDpi = m_dpiDraft > 0 ? m_dpiDraft : m_dpi;
    const double curZoomShow = m_zoomDraft > 0 ? m_zoomDraft : curZoom;

    for (int ii = 0; ii < m_items.size(); ++ii) {
        const Item &it = m_items.at(ii);
        switch (it.kind) {
        case KSliderDpi: {
            const double frac = (curDpi - kDpiMin) / double(kDpiMax - kDpiMin);
            drawSlider(it, frac, QStringLiteral("%1 dpi").arg(curDpi));
            break;
        }
        case KSliderZoom: {
            const double frac = (curZoomShow - kZoomMin) / double(kZoomMax - kZoomMin);
            drawSlider(it, frac, QStringLiteral("%1%").arg(int(curZoomShow)));
            break;
        }
        case KDropRes:
            drawDrop(ii, it, QStringLiteral("分辨率"),
                     (fwNow > 0 && fhNow > 0) ? QStringLiteral("%1×%2").arg(fwNow).arg(fhNow)
                                              : QStringLiteral("—"),
                     m_openDrop == KDropRes);
            break;
        case KDropDpi:
            drawDrop(ii, it, QStringLiteral("常用"), QStringLiteral("%1 dpi").arg(curDpi),
                     m_openDrop == KDropDpi);
            break;
        case KDropZoom:
            drawDrop(ii, it, QStringLiteral("常用"), QStringLiteral("%1%").arg(int(curZoom)),
                     m_openDrop == KDropZoom);
            break;
        case KResItem: {
            const Res &rp = kResPresets[it.value];
            const bool active = (fwNow == rp.w && fhNow == rp.h);
            m_ui.roundRect(p, it.r, m_ui.dp(5),
                           active ? QColor(0x2D, 0x6C, 0xDF, 0xE6)
                                  : QColor(255, 255, 255, 0x12));
            // 标签写出"比例 + 逻辑尺寸"：用户是带着意图选的（想要 16:9 / 想要桌面感），
            // 只给一串像素数字等于让他自己算
            const int dpw = int(std::lround(rp.w * 160.0 / rp.dpi));
            const int dph = int(std::lround(rp.h * 160.0 / rp.dpi));
            m_ui.label(p, QStringLiteral("%1×%2  %3  %4×%5dp")
                              .arg(rp.w).arg(rp.h).arg(ratioName(double(rp.w) / rp.h))
                              .arg(dpw).arg(dph),
                       it.r.center().x(), it.r.center().y() + m_ui.dp(3.4), 8.2,
                       active ? QColor(0xFF, 0xFF, 0xFF) : QColor(0xDD, 0xE2, 0xEA), active,
                       Qt::AlignHCenter);
            break;
        }
        case KDpiItem: {
            const int d = kDpiPresets[it.value];
            const bool active = d == m_dpi;
            m_ui.roundRect(p, it.r, m_ui.dp(5),
                           active ? QColor(0x2D, 0x6C, 0xDF, 0xE6)
                                  : QColor(255, 255, 255, 0x12));
            m_ui.mono(p, QStringLiteral("%1 dpi").arg(d), it.r.center().x(),
                      it.r.center().y() + m_ui.dp(3.4), 8.4,
                      active ? QColor(0xFF, 0xFF, 0xFF) : QColor(0xDD, 0xE2, 0xEA),
                      Qt::AlignHCenter);
            break;
        }
        case KZoomItem: {
            const double z = kZoomPresets[it.value];
            const bool active = std::abs(curZoom - z) < 1.0;
            m_ui.roundRect(p, it.r, m_ui.dp(5),
                           active ? QColor(0x2D, 0x6C, 0xDF, 0xE6)
                                  : QColor(255, 255, 255, 0x12));
            m_ui.mono(p, QStringLiteral("%1%").arg(int(z)), it.r.center().x(),
                      it.r.center().y() + m_ui.dp(3.4), 8.4,
                      active ? QColor(0xFF, 0xFF, 0xFF) : QColor(0xDD, 0xE2, 0xEA),
                      Qt::AlignHCenter);
            break;
        }
        default:
            break;
        }
    }
    Q_UNUSED(bh);
    p.restore();

    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(QColor(255, 255, 255, 0x1F), 1));
    p.drawRoundedRect(r, rad, rad);
}

void SettingsPanel::trigger(const Item &it) {
    switch (it.kind) {
    case KClose:
        closePanel("click-close");
        return;
    case KDpi:
        if (it.value == m_dpi) return;
        m_dpi = it.value;
        qInfo().noquote() << QStringLiteral("设置面板：dpi → %1（win=%2）")
                                 .arg(m_dpi).arg(m_win ? m_win->winId() : -1);
        emit dpiChanged(m_dpi);
        update();
        return;
    case KRes: {
        const Res &rp = kResPresets[it.value];
        qInfo().noquote() << QStringLiteral("设置面板：分辨率 → %1×%2").arg(rp.w).arg(rp.h);
        emit resolutionChanged(rp.w, rp.h);
        update();
        return;
    }
    case KCover: {
        const bool on = it.value != 0;
        if (m_win && m_win->cover() == on) return;
        qInfo().noquote() << QStringLiteral("设置面板：显示模式 → %1").arg(on ? "铺满" : "适应");
        emit coverChanged(on);
        update();
        return;
    }
    case KStrict: {
        const bool on = it.value != 0;
        // 已经就是这个状态就不重复发（避免每次都重建/改分辨率）
        if (m_strict == on && (!m_win || m_win->strictRes() == on)) return;
        m_strict = on;
        qInfo().noquote() << QStringLiteral("设置面板：分辨率方式 → %1")
                                     .arg(on ? "锁定分辨率" : "跟随窗口");
        emit strictResChanged(on);
        update();
        return;
    }
    case KRatio: {
        const Ratio &rp = kRatioPresets[it.value];
        qInfo().noquote() << QStringLiteral("设置面板：比例 → %1").arg(QString::fromLatin1(rp.name));
        emit ratioPicked(rp.r);
        update();
        return;
    }
    case KDropRes:
    case KDropDpi:
    case KDropZoom:
        m_openDrop = (m_openDrop == it.kind) ? KNone : it.kind;
        qInfo().noquote() << QStringLiteral("设置面板：下拉 %1 → %2")
                                 .arg(it.kind == KDropRes ? "分辨率"
                                      : (it.kind == KDropDpi ? "密度" : "缩放"))
                                 .arg(m_openDrop == KNone ? "收起" : "展开");
        fitToContent();
        update();
        return;
    case KResItem: {
        const Res &rp = kResPresets[it.value];
        m_openDrop = KNone;
        qInfo().noquote() << QStringLiteral("设置面板：分辨率 → %1×%2@%3")
                                 .arg(rp.w).arg(rp.h).arg(rp.dpi);
        emit resolutionChanged(rp.w, rp.h, rp.dpi);
        fitToContent();
        update();
        return;
    }
    case KDpiItem: {
        const int d = kDpiPresets[it.value];
        m_openDrop = KNone;
        qInfo().noquote() << QStringLiteral("设置面板：dpi → %1（下拉）").arg(d);
        m_dpi = d;
        emit dpiChanged(d);
        fitToContent();
        update();
        return;
    }
    case KZoomItem: {
        const double z = kZoomPresets[it.value];
        m_openDrop = KNone;
        qInfo().noquote() << QStringLiteral("设置面板：缩放 → %1%（下拉）").arg(int(z));
        emit zoomChanged(z);
        fitToContent();
        update();
        return;
    }
    case KOrient: {
        // 0=自动 → mode -1；1=竖屏 → 0；2=横屏 → 1（与 MacDesk 的 rotOpts 一一对应）
        const int mode = it.value == 0 ? -1 : (it.value == 1 ? 0 : 1);
        m_orient = mode;
        qInfo().noquote() << QStringLiteral("设置面板：方向 → %1")
                                 .arg(mode < 0 ? "自动（跟随 App）" : (mode == 0 ? "竖屏" : "横屏"));
        emit orientationChanged(mode);
        update();
        return;
    }
    case KQuality:
        m_quality = it.value;
        qInfo().noquote() << QStringLiteral("设置面板：画质 → %1").arg(it.value);
        emit qualityChanged(it.value);
        update();
        return;
    case KOneToOne:
        qInfo() << "设置面板：1:1 内容像素";
        emit oneToOne();
        update();
        return;
    case KZoom: {
        const double want = kZoomPresets[it.value];
        qInfo().noquote() << QStringLiteral("设置面板：缩放 → %1%").arg(int(want));
        emit zoomChanged(want);
        update();
        return;
    }
    case KKey: {
        const bool uhid = it.value == 0;
        if (m_win && m_win->keyUhid() == uhid) return;
        qInfo().noquote() << QStringLiteral("设置面板：键盘 → %1")
                                     .arg(uhid ? "真键盘" : "注入");
        emit keyModeChanged(uhid);
        update();
        return;
    }
    case KRight: {
        if (m_win && int(m_win->rightClick()) == it.value) return;
        qInfo().noquote() << QStringLiteral("设置面板：右键 → %1")
                                     .arg(it.value ? "穿透" : "返回");
        emit rightClickChanged(it.value);
        update();
        return;
    }
    case KSection: {
        if (it.value < 0 || it.value >= GCount) return;
        m_collapsed ^= (1 << it.value);
        QSettings(QStringLiteral("androdesk"), QStringLiteral("app"))
            .setValue(QStringLiteral("panel_collapsed"), m_collapsed);
        qInfo().noquote() << QStringLiteral("设置面板：分组 %1 → %2")
                                     .arg(QString::fromUtf8(sectionName(it.value)))
                                     .arg(folded(it.value) ? "收起" : "展开");
        // 收起/展开 = 可用高度变了：按内容重算 + 重绘（同时会打尺寸日志）
        fitToContent();
        update();
        return;
    }
    case KInput: {
        const MouseMode want = static_cast<MouseMode>(it.value);
        if (m_win && m_win->mouseMode() == want) return;
        qInfo().noquote() << QStringLiteral("设置面板：输入方式 → %1").arg(mouseModeLabel(want));
        emit inputModeChanged(it.value);
        update();
        return;
    }
    case KAction:
        qInfo().noquote() << QStringLiteral("设置面板：动作 kind=%1").arg(it.value);
        emit actionRequested(it.value);
        update();
        return;
    default:
        return;
    }
}

// 滑条：像素 → 值。左右留出 8dp 作为端点内边距，避免旋钮贴边点不到。
// 滑条的轨道区间：左边留 pad，右边留出“数值文字”的宽度。
// 以前绘制用 right-64 算轨道、取值却用 right-pad 算，于是：点在旋钮上会得到偏小的值、
// 拖到可见轨道最右端也到不了最大值（面板缩窄后误差从 23% 涨到 28%，手感直接崩）。
void SettingsPanel::sliderTrack(const Item &it, double *x0, double *x1) const {
    const double pad = m_ui.dp(9);
    *x0 = it.r.left() + pad;
    // 64dp 是右侧数值列的位置（drawSlider 里 mono 文字右对齐到 right-9），轨道不能压到它
    *x1 = it.r.right() - m_ui.dp(64);
}

int SettingsPanel::sliderValue(const Item &it, double x) const {
    double x0 = 0, x1 = 0;
    sliderTrack(it, &x0, &x1);
    const double t = (x1 > x0) ? qBound(0.0, (x - x0) / (x1 - x0), 1.0) : 0.0;
    if (it.kind == KSliderDpi) {
        const int v = kDpiMin + int(std::lround(t * (kDpiMax - kDpiMin) / kDpiStep)) * kDpiStep;
        return qBound(kDpiMin, v, kDpiMax);
    }
    const int v = kZoomMin + int(std::lround(t * (kZoomMax - kZoomMin) / kZoomStep)) * kZoomStep;
    return qBound(kZoomMin, v, kZoomMax);
}

void SettingsPanel::sliderApply(const Item &it, double x) {
    const int v = sliderValue(it, x);
    if (it.kind == KSliderDpi) {
        if (v == m_dpiDraft) return;
        m_dpiDraft = v;
    } else {
        if (std::abs(v - m_zoomDraft) < 0.5) return;
        m_zoomDraft = v;
    }
    update();          // 拖动中只重绘（真下发很贵：要重建编码器）
}

void SettingsPanel::sliderCommit() {
    if (m_dpiDraft > 0) {
        const int v = m_dpiDraft;
        m_dpiDraft = -1;
        if (v != m_dpi) {
            m_dpi = v;
            qInfo().noquote() << QStringLiteral("设置面板：dpi → %1（滑条）").arg(v);
            emit dpiChanged(v);
        }
    }
    if (m_zoomDraft > 0) {
        const double z = m_zoomDraft;
        m_zoomDraft = -1;
        const double cur = m_win ? m_win->zoomPercent() : 100.0;
        if (std::abs(z - cur) >= 0.5) {
            qInfo().noquote() << QStringLiteral("设置面板：缩放 → %1%（滑条）").arg(int(z));
            emit zoomChanged(z);
        }
    }
    m_dragSlider = KNone;
    update();
}

void SettingsPanel::debugClick(int target, int value) {
    int kind = KNone;
    switch (target) {
    case DbgDpiSlider: kind = KSliderDpi; break;
    case DbgZoomSlider: kind = KSliderZoom; break;
    case DbgDropRes: kind = KDropRes; break;
    case DbgDropDpi: kind = KDropDpi; break;
    case DbgDropZoom: kind = KDropZoom; break;
    case DbgResItem: kind = KResItem; break;
    case DbgDpiItem: kind = KDpiItem; break;
    case DbgZoomItem: kind = KZoomItem; break;
    case DbgToggleGroup: kind = KSection; break;
    case DbgRight0: kind = KRight; value = 0; break;
    case DbgRight1: kind = KRight; value = 1; break;
    case DbgStrict0: kind = KStrict; value = 0; break;
    case DbgStrict1: kind = KStrict; value = 1; break;
    case DbgRatio: kind = KRatio; break;
    default: return;
    }
    QRectF r;
    for (const Item &it : m_items) {
        if (it.kind != kind) continue;
        // 同类多枚的（下拉项 / 组表头 / 右键两档）用 value 选具体那一个
        if (target == DbgResItem || target == DbgDpiItem || target == DbgZoomItem
            || target == DbgToggleGroup || target == DbgRight0 || target == DbgRight1
            || target == DbgStrict0 || target == DbgStrict1 || target == DbgRatio) {
            if (it.value != value) continue;
        }
        r = it.r;
        break;
    }
    if (r.isEmpty()) {
        qWarning().noquote() << QStringLiteral("冒烟：找不到目标控件 target=%1 value=%2")
                                    .arg(target).arg(value);
        return;
    }
    const QPointF c = r.center();
    QMouseEvent press(QEvent::MouseButtonPress, c, Qt::LeftButton, Qt::LeftButton,
                      Qt::NoModifier);
    mousePressEvent(&press);
    QMouseEvent rel(QEvent::MouseButtonRelease, c, Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    mouseReleaseEvent(&rel);
    qInfo().noquote() << QStringLiteral("冒烟：点击 target=%1 value=%2 rect=%3,%4 %5x%6")
                             .arg(target).arg(value)
                             .arg(int(r.left())).arg(int(r.top()))
                             .arg(int(r.width())).arg(int(r.height()));
}

void SettingsPanel::mousePressEvent(QMouseEvent *e) {
    for (const Item &it : m_items) {
        if (!it.r.contains(e->position())) continue;
        if (it.kind == KSliderDpi || it.kind == KSliderZoom) {
            m_dragSlider = it.kind;
            sliderApply(it, e->position().x());
            return;
        }
        trigger(it);
        return;
    }
    // 空白处不关自己：面板里误触概率高，收起交给 Esc / 点别处
}

void SettingsPanel::mouseReleaseEvent(QMouseEvent *e) {
    Q_UNUSED(e);
    if (m_dragSlider != KNone) sliderCommit();
    QWidget::mouseReleaseEvent(e);
}

void SettingsPanel::mouseMoveEvent(QMouseEvent *e) {
    if (m_dragSlider != KNone) {
        for (const Item &it : m_items) {
            if (it.kind != m_dragSlider) continue;
            sliderApply(it, qBound(it.r.left(), e->position().x(), it.r.right()));
            return;
        }
    }
    int hit = -1;
    for (int i = 0; i < m_items.size(); ++i) {
        if (m_items.at(i).r.contains(e->position())) {
            hit = i;
            break;
        }
    }
    if (hit != m_hover) {
        m_hover = hit;
        update();
    }
}

void SettingsPanel::leaveEvent(QEvent *e) {
    if (m_hover != -1) {
        m_hover = -1;
        update();
    }
    QWidget::leaveEvent(e);
}

void SettingsPanel::keyPressEvent(QKeyEvent *e) {
    if (e->key() == Qt::Key_Escape) {
        closePanel("esc");
        return;
    }
    QWidget::keyPressEvent(e);
}

void SettingsPanel::focusOutEvent(QFocusEvent *e) {
    QTimer::singleShot(120, this, [this] {
        if (!underMouse() && !hasFocus()) closePanel("focusout");
    });
    QWidget::focusOutEvent(e);
}

} // namespace ad