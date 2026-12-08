// SettingsPanel —— 点窗口标题栏中间的箭头弹出的"本窗口设置面板"。
//
// 形态：一个独立的顶层窗口（不是画在 guest 窗口里的面板）。理由和开始菜单一样 ——
// guest 窗口是 Qt::FramelessWindowHint + 透明边距，面板若画在同一个窗口里会被圆角裁掉，
// 也没法伸到窗口外面。
//
// 面板尺寸放不下七个小节平铺，所以内容按四个组（画面/显示/输入/操作）折叠；
// 组表头自己就是命中项（KSection），点一下收起/展开，状态存 QSettings，下次打开还记得。
//
// 内容只放**当场能生效**的东西（不做假开关）：
//   · 密度 dpi：设备侧 `DPI <win> <dpi>`（virtual display resize），实时生效
//   · 显示模式：适应（留黑边）/ 铺满（裁切），宿主侧 texGeom 的 cover 参数
//   · 操作：全屏/还原、最小化、挂起（关闭）、停止 App（force-stop）
// 每 App 的 dpi/显示模式由 Shell 持久化，下次开同一个 App 自动带上。
#pragma once

#include "Ui.h"

#include <QIcon>
#include <QRectF>
#include <QVector>
#include <QWidget>

class QTimer;

namespace ad {

class GuestWindow;

class SettingsPanel : public QWidget {
    Q_OBJECT
public:
    enum Action {
        ActFullscreen = 0,
        ActMinimize = 1,
        ActSuspend = 2,
        ActStopApp = 3,
        ActRelaunch = 4,
    };

    explicit SettingsPanel(QObject *parent = nullptr);

    // 绑定目标窗口：标题/图标/当前 dpi 都从它读
    // 面板回填：dpi 之外还要带上**持久化在档案里的画质/方向/锁定分辨率**，否则面板永远
    // 显示默认值（画质恒为“标准”、方向靠 fw>fh 猜、锁定开关靠窗口对象）——
    // 用户会以为这些设置没被记住。
    // orient：0=竖 1=横 -1=档案里从未存过（此时退回“用帧尺寸猜”）。
    void bind(GuestWindow *w, int dpi, int quality = 1, int orient = -1, bool strict = false);
    void openNear(const QRect &anchorScreenRect);   // 贴目标窗口右侧（放不下就贴左侧）
    void closePanel(const char *why);
    GuestWindow *target() const { return m_win; }
    // ---- 冒烟/调试：合成一次鼠标点击，走**真实的命中+响应**路径 ----
    // （桌面窗口多的时候面板经常被别的程序压住，鼠标点不到，但没有理由因此不测 UI 路径）
    enum DebugTarget {
        DbgDpiSlider = 0, DbgZoomSlider, DbgDropRes, DbgDropDpi, DbgDropZoom,
        DbgResItem, DbgDpiItem, DbgZoomItem,
        DbgToggleGroup,        // value = 组下标：折叠/展开该组（走真实命中路径）
        DbgRight0,             // 右键行为 → 返回
        DbgRight1,             // 右键行为 → 穿透
        DbgStrict0,            // 分辨率 → 跟随窗口
        DbgStrict1,            // 分辨率 → 锁定分辨率
        DbgRatio,              // 常见比例，value = kRatioPresets 下标
    };
    void debugClick(int target, int value = 0);

signals:
    void dpiChanged(int dpi);
    void coverChanged(bool on);
    void inputModeChanged(int mode);      // 0=触摸 1=注入鼠标 2=真鼠标(uhid)
    void keyModeChanged(bool uhid);      // true = 真键盘(uhid)、false = 注入
    void rightClickChanged(int mode);    // 0=返回 1=穿透（RightClick 的数值）
    // 锁定分辨率（从 MacDesk 移植）：true = 虚拟屏恒为档案 W×H×dpi，拖窗口不再改分辨率
    void strictResChanged(bool on);
    // 分辨率改了（下拉预设 / 常见比例 / 自定义）。dpi 一并带：0 = 保持当前。
    // MacDesk 的预设表是 {w,h,dpi} 三元组，只改 w/h 会得到"比例对了但 dp 是怪值"的屏。
    void resolutionChanged(int w, int h, int dpi = 0);
    // 常见比例：高度沿用当前 VD，宽 = 高 × 比例（偶数化），具体像素由 Shell 算
    void ratioPicked(double ratio);
    void zoomChanged(double pct);
    void dpiStep(int delta);        // 步进：±10 dpi
    void zoomStep(int delta);       // 步进：±5%
    void oneToOne();                // 1:1：分辨率 = 当前内容像素、缩放 = 100%
    void qualityChanged(int preset);  // 0=省流(30fps/4Mbps) 1=标准(60/10M) 2=高清(60/20M)
    void orientationChanged(int mode);   // 三档（照 MacDesk）：-1=自动（跟随 App） 0=竖屏 1=横屏
    void actionRequested(int kind);
    void closed();

protected:
    void paintEvent(QPaintEvent *e) override;
    void mousePressEvent(QMouseEvent *e) override;
    void mouseMoveEvent(QMouseEvent *e) override;
    void mouseReleaseEvent(QMouseEvent *e) override;
    void leaveEvent(QEvent *e) override;
    void keyPressEvent(QKeyEvent *e) override;
    void focusOutEvent(QFocusEvent *e) override;

private:
    // 命中项：kind 决定点击行为。绘制与命中共用同一批矩形（不搞两套几何）。
    enum Kind {
        KNone = 0,
        KInner = 1,
        KClose = 2,
        KDpi = 3,
        KCover = 4,
        KAction = 5,
        KRes = 6,
        KInput = 7,
        KZoom = 8,
        KStepDpi = 9,
        KStepZoom = 10,
        KOneToOne = 11,
        KQuality = 12,
        KOrient = 13,
        // ---- 滑条 / 下拉（用户要求：密度、缩放用滑条；分辨率、常用值用下拉）----
        KSliderDpi = 14,      // 值 = 当前 dpi（96..640，步进 10）
        KSliderZoom = 15,     // 值 = 当前缩放百分比（25..400，步进 5）
        KDropRes = 16,        // 下拉头：分辨率
        KDropDpi = 17,        // 下拉头：常用 dpi
        KDropZoom = 18,       // 下拉头：常用缩放
        KResItem = 19,        // 展开项：value = kResPresets 下标
        KDpiItem = 20,        // 展开项：value = kDpiPresets 下标
        KZoomItem = 21,       // 展开项：value = kZoomPresets 下标
        KKey = 22,            // 键盘输入模式：value 0=真键盘(uhid) 1=注入
        KSection = 23,        // 可点击的组表头：value = 组下标（▾ 展开 / ▸ 收起）
        KRight = 24,          // 右键行为：value 0=返回 1=穿透
        KRatio = 25,          // 锁定分辨率/自由比例：value = kRatioPresets 下标
        KStrict = 26,         // 锁定分辨率：value 0=跟随窗口 1=锁定分辨率（VD 永远是档案 W×H）
    };
    struct Item {
        QRectF r;
        int kind = KNone;
        int value = 0;
    };

    void relayout();
    void trigger(const Item &it);
    bool folded(int group) const;      // 该组是否收起（panel_collapsed 的对应位）
    // 唯一高度来源：重排一次、取所有命中矩形最靠下的 bottom，再按它 resize。
    // （以前的手写公式和 relayout 早漂了，删掉公式只留这条路径）
    void fitToContent();
    // 滑条：像素 → 值（按该 kind 的取值范围与步进）
    // 滑条可拖区间 = 绘制区间（同一份几何，否则“点在旋钮上”和“拖到最右”对不上号）
    void sliderTrack(const Item &it, double *x0, double *x1) const;
    int sliderValue(const Item &it, double x) const;
    void sliderApply(const Item &it, double x);      // 拖动中只改草稿 + 重绘
    void sliderCommit();                             // 松手才真正下发（重建编码器很贵）

    Ui m_ui;
    GuestWindow *m_win = nullptr;
    int m_dpi = 120;
    int m_openDrop = KNone;      // 当前展开的下拉（同一时刻只开一个）
    int m_dragSlider = KNone;    // 正在拖的滑条 kind
    int m_dpiDraft = -1;         // 拖动中的草稿值（松手才生效）
    double m_zoomDraft = -1;
    QVector<Item> m_items;
    QRectF m_statusRect;                 // 标题下两行状态（虚拟屏 / 帧率）
    int m_collapsed = 0;                 // 组收起位掩码：1 = 收起（见 cpp 里的默认值）
    double m_groupH[4] = {0, 0, 0, 0};   // 各组表头 + 内容的总高度（日志/复验用）
    int m_hover = -1;
    int m_quality = 1;               // 0=省流 1=标准 2=高清（默认标准）
    int m_orient = -1;               // 持久化的方向：0=竖 1=横 -1=未知（回退到帧尺寸推断）
    bool m_strict = false;           // 持久化的“锁定分辨率”：面板自己的权威状态
    QRectF m_closeRect;
    QRectF m_titleRect;
    QTimer *m_tick = nullptr;
};

} // namespace ad