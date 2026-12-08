// GuestWindow —— 一个 Android App = 一个独立的系统顶层窗口。
//
// 与之前的"宿主画布里的假窗口"的区别（这才是用户要的原生形态）：
//   · 窗口栈 / z-order / 焦点 / Alt+Tab / 贴边分屏 / 工作区 / 最小化 → 全部交给系统 WM（Muffin）
//   · 无边框 + ARGB 透明，圆角和阴影由我们自己画在透明边距里（保留源项目的 chrome 观感）
//   · 拖动与缩放交给 WM（QWindow::startSystemMove/startSystemResize），手感比自绘更好
//   · 每个窗口在系统任务栏里有自己的条目（标题=应用名，图标=Android 应用图标）
//
// 保留的源语义：
//   · 关闭 = 挂起（不杀进程、不释放虚拟屏），再从开始菜单点同一个 App 会秒回画面
//   · 输入：按下即 DOWN、MOVE 16ms 节流、UP 补齐到 60ms、黑边内不注入
//   · texGeom / slotToGuest 是几何的唯一来源（所见即所点）
#pragma once

#include "AppTypes.h"
#include "DeviceSession.h"
#include "Ui.h"

#include <QElapsedTimer>
#include <QIcon>
#include <QImage>
#include <QPoint>
#include <QWidget>

class QTimer;

class QResizeEvent;

namespace ad {

// 滚轮方向（全局）：默认按 scrcpy/Windows 习惯 —— 滚轮向上 = AXIS_VSCROLL 正值（内容往上翻）。
// 为什么需要开关：有些 App（尤其是列表/阅读类）作者的方向感与桌面相反，用户会感觉"反的"；
// 这里给一个进程级的反转开关（托盘里可切，写盘持久化），不必为每个 App 单独调。
namespace wheel {
bool natural();
void setNatural(bool on);
}   // namespace wheel

// 鼠标三档（数值与设备侧 MMODE 参数一致，别的模块按 int 存取不会再错位）：
//   Touch     = 老路子，TOUCH 注入（手指语义，App 是主力场景，手感不能变）
//   MouseSdk  = 注入鼠标：设备侧走 pointer_id=-1 的 MOUSE 注入（有 hover / BUTTON_PRESS /
//               滚轮轴），桌面类、浏览器类 App 才认得出"这是鼠标"
//   MouseUhid = 真鼠标：设备侧建 HID 鼠标，主机捕获指针、隐藏光标，只发相对位移
enum class MouseMode { Touch = 0, MouseSdk = 1, MouseUhid = 2 };

/** 面板/日志用的中文档名：触摸 / 注入鼠标 / 真鼠标 */
QString mouseModeLabel(MouseMode m);

// 右键行为（数值即持久化值）：
//   Back        = 当导航键（KEYCODE_BACK），触摸/注入鼠标档的老手感
//   Passthrough = 把真实右键（SECONDARY）转发给 App，浏览器/桌面类 App 才出上下文菜单
// 为什么不再用 Shift 反转：用户要的是“两个明确选项”，Shift 再插一杠会让选项失效。
enum class RightClick { Back = 0, Passthrough = 1 };

class GuestWindow : public QWidget {
    Q_OBJECT
public:
    GuestWindow(DeviceSession *session, int winId, const AppEntry &app, QObject *parent = nullptr);

    int winId() const { return m_winId; }
    const AppEntry &app() const { return m_app; }
    DeviceSession *session() const { return m_session; }
    bool suspended() const { return m_suspended; }

    // 设备侧就绪后调用（虚拟屏已经建好）
    void setRemoteReady(bool ready);
    void resumeRemote();          // 从挂起中恢复：设备侧 RESUME + 重新显示
    void suspendRemote();         // 关闭 = 挂起

    void setStatusText(const QString &text) { m_status = text; update(); }
    // 临时提示（如“图片已发送到手机相册”）：几秒后自动清掉，
    // 但如果期间已被真正的错误文案覆盖（值变了）就不能清，否则会把错误抹掉。
    void toastStatus(const QString &text, int ms);
    // ---- 标题栏三键 + 显示模式 ----
    bool cover() const { return m_cover; }          // true=铺满（裁切），false=适应（黑边）
    MouseMode mouseMode() const { return m_mouseMode; }
    void setMouseMode(MouseMode m);
    // 键盘输入模式（每个 App 单独可调）：true = 真键盘（设备侧 uhid，系统当成外接键盘）、
    // false = 注入（SOURCE_KEYBOARD）。有些 App/输入法对 uhid 的响应和注入不同，所以做成可选。
    void setKeyUhid(bool on);
    bool keyUhid() const { return m_keyUhid; }
    // 右键行为（每个 App 单独可选）：完全由这个值决定，和 Shift 无关
    void setRightClick(RightClick m);
    RightClick rightClick() const { return m_rightClick; }
    // 缩放比例：显示这块虚拟屏时"1 虚拟屏像素 = 多少屏幕像素"，是**用户设定的量**。
    // 按这里的定义反过来推：VD = 内容槽位 ÷ 缩放。于是
    //   · 拖窗口（槽位变，缩放不变）→ 改的是**虚拟屏分辨率**
    //   · 改缩放（槽位不变）→ 改的也是虚拟屏分辨率，窗口纹丝不动
    // 若把缩放做成窗口大小的派生值，两者就绑成一个自由度了（"调整窗口大小变成了调整缩放"）。
    double zoomPercent() const;                     // 用户设定值；没设定过则回落实测值
    double measuredZoomPercent() const;             // 内容槽位 / VD（诊断、日志用）
    void setZoomPct(double pct);                    // 只记录不变量，几何由 Shell 算
    QSize contentPixelSize() const;                 // 内容区像素尺寸（1:1 要用）
    int rotation() const { return m_displayRot; }
    void setRotation(int rot);                      // 0..3（设备侧 display.getRotation()）
    // 只有"出生 / 换方向 / 从挂起恢复"这类**需要定窗口尺寸**的场合才调它（窗口 = VD × 缩放）
    void sizeWindowForZoom(double pct, int vdW, int vdH);
    void setCover(bool on);
    // 锁定分辨率（从 MacDesk 移植）：开 = 虚拟屏永远是档案里那个 W×H×dpi，
    // 拖窗口/全屏都**不再改分辨率**，窗口只决定显示缩放（可能黑边或裁切）。
    // 为什么需要：有些 App 一被拖动改分辨率就布局错乱/拒绝重布局；
    // 以及用户"指定了分辨率"之后就应该一直用这个分辨率。
    void setStrictRes(bool on);
    bool strictRes() const { return m_strictRes; }
    void toggleMaximize();
    void minimizeWindow();
    double titleBarHeight() const;                  // 全屏/最大化时返回 0
    void setAppIcon(const QIcon &icon);
    // 重新写一次 WM_CLASS（同一个值）：Cinnamon 只在 WM_CLASS **变化**时才重新解析
    // "这个窗口属于哪个 App"。子进程先把 .desktop 条目写好再去刷新，任务栏就能拿到
    // App 自己的图标/名字（否则第一次打开时 AppSystem 还没索引到新文件，只能退回通用图标）。
    void refreshWmClass();
    // ---- 窗口状态持久化（位置 / 大小 / 是否最大化）----
    // 为什么需要：一窗口一进程之后，"关窗再开"是一个**新进程新窗口**，不再像以前那样复用
    // 同一个 QWidget，用户调好的位置和大小会全部回落到默认值。
    // 存档键与档案同一个文件：profile/<serial>/<pkg>@<user>/geom_x|y|w|h|max
    void restoreSavedGeometry();
    void saveGeometryNow();
    void saveGeometrySoon();
    // 进程要退了：冻结窗口状态的存盘。
    // 为什么必须冻：窗口被销毁/父进程退出时，WM 会先把窗口"取消最大化"，那一串
    // WindowStateChange 会把用户真正的状态（max=true）覆盖成 max=false + 还原后的坐标，
    // 于是"最大化关窗，再开就不是最大化"。
    void pauseGeometrySaving() { m_geoFrozen = true; }

public slots:
    void onFrameReady();

protected:
    void paintEvent(QPaintEvent *e) override;
    void mousePressEvent(QMouseEvent *e) override;
    void mouseMoveEvent(QMouseEvent *e) override;
    void mouseReleaseEvent(QMouseEvent *e) override;
    void wheelEvent(QWheelEvent *e) override;
    void keyPressEvent(QKeyEvent *e) override;
    void keyReleaseEvent(QKeyEvent *e) override;
    // 失焦要把“等配对吞掉抬起”的标记清掉，否则下次 V 的抬起会被误吞
    void focusOutEvent(QFocusEvent *e) override;
    // 本机输入法（fcitx/ibus）组字完成后把**文本**送进 guest。
    // 为什么要这条：用 PC 键盘打字时中文是在主机侧组字完成的，Qt 只给 commitString，
    // 不会给一串按键；不接这个事件的话，中文永远打不进 App。
    void inputMethodEvent(QInputMethodEvent *e) override;
    QVariant inputMethodQuery(Qt::InputMethodQuery q) const override;
    void closeEvent(QCloseEvent *e) override;
    void resizeEvent(QResizeEvent *e) override;
    void moveEvent(QMoveEvent *e) override;
    void changeEvent(QEvent *e) override;
    void showEvent(QShowEvent *e) override;
    void leaveEvent(QEvent *e) override;
    // 触控板/触摸屏的原生手势（QNativeGesture 的 Zoom）
    bool event(QEvent *e) override;

signals:
    void windowClosed(GuestWindow *w);
    void requestGlobalMenu(GuestWindow *w);
    void requestSettings(GuestWindow *w);      // 点标题栏中间的箭头：开这个窗口的设置面板
    // 窗口被 WM 改了尺寸（拖边框/最大化/还原）→ 缩放不变，按 VD=槽位/缩放 重算分辨率。
    // 去抖 150ms 后才发，避免拖动过程中每帧重建编码器。
    void contentGeometryChanged(GuestWindow *w);

private:
    enum class Edge { None, Top, Left, Right, Bottom, TL, TR, BL, BR };
    void applyWmClass();          // 每窗口独立 WM_CLASS（任务栏分组靠它）
    void relayoutTitleBar(const QRectF &vis);      // 三键命中矩形（绘制与命中共用）
    QRectF handleRect() const;                     // 标题栏正中的箭头热区（现算，不缓存）
    void paintTitleBar(QPainter &p, const QRectF &vis);
    bool m_cover = false;
    bool m_strictRes = false;      // 锁定分辨率：开了之后 Shell::resizeVdToSlot() 完全不动 VD
    MouseMode m_mouseMode = MouseMode::Touch;
    int m_buttons = 0;             // 当前按下的键位图（Qt/Android/HID 三家同值：1/2/4/8/16）
    int m_bindKey[5] = {0, 0, 0, 0, 0};   // 按下时被 mouse-bind 绑成按键的 keycode（抬起要补 UP）
    bool m_relative = false;       // 真鼠标：指针是否已被捕获
    QPoint m_relAnchor;            // 捕获期间指针的回中锚点（屏幕坐标）
    qint64 m_lastRelLogMs = 0;     // 相对位移日志抽稀（60Hz 逐条打会刷爆日志）
    int m_keyRepeat = 0;           // 自动重复计数（注入档透传给设备侧 KeyEvent.repeat）
    bool m_keyUhid = true;
    RightClick m_rightClick = RightClick::Back;   // 默认返回（不改老手感）
    QRectF m_titleBar, m_btnMin, m_btnMax, m_btnClose;
    bool m_hoverMin = false, m_hoverMax = false, m_hoverClose = false;
    QIcon m_icon;
    QString wmClassId() const;
    bool m_wmClassApplied = false;
    Edge edgeAt(const QPointF &p) const;
    QRectF visibleRect() const;
    QRectF contentSlot() const;
    bool inputReady() const;
    // 顶部裁切：把虚拟屏顶部那条系统装饰（状态栏）从画面里去掉。
    // 开了 SHOULD_SHOW_SYSTEM_DECORATIONS 后 App 会按真实 inset 把顶部让出来，
    // 但窗口里那片区域对用户是纯浪费（手机自己的状态栏还在手机上）。
    int cropTopPx() const;
    // 窗口坐标 → guest 逻辑坐标（已把裁切补回去，保证“看到的就是点到的”）
    QPointF toGuestPoint(const QPointF &local) const;
    // ---- 双指捏合（缩放）----
    // 设备侧本来就有 MULTI/注入多指的通道（Ctl.MULTI → Inject.touchMulti），宿主侧以前从没发过。
    // 桌面没有触屏，所以用 Ctrl + 左键拖动模拟两指：上拖=张开(放大)，下拖=捏合(缩小)；
    // 触控板的原生缩放手势（QNativeGesture Zoom）走同一条合成路径。
    // 发一次多指事件。singlePointer=true 只带 p0（ACTION_DOWN / ACTION_UP 必须如此，
    // 带两个指针时平台会把事件压成单指 —— 实测探针只收到 ptrs=1 p1=…，App 永远捏不动）。
    void sendPinch(int action, int actionIndex, const QPointF &a, const QPointF &b,
                   qint64 downMs, bool singlePointer);
    void pinchBegin(const QPointF &guestPt, double startDist);   // 旧"镜像拖动"方案（保留但默认不用）
    // ---- 方案 1：Ctrl + 滚轮（围绕鼠标位置做"步进捏合"，路径带随机抖动，像人手） ----
    void wheelPinchStep(int notches, const QPointF &centerGuest);
    void wheelPinchTick();
    void wheelPinchEnd(const char *why);
    void wheelPinchResetForNewCtrl();   // Ctrl 重按/松开 → 结束当前捏合并把间距复位
    // ---- 方案 2：Ctrl 点第一处 = 起点，Ctrl 在第二处按住拖动 = 两指捏合 ----
    void anchorPinchBegin(const QPointF &second);
    void anchorPinchUpdate(const QPointF &moved);
    void anchorPinchEnd();
    // 全局开关（系统设置里改，值在 app.conf 的 pinch_enabled）
    static bool pinchEnabledFromConfig();
    // 初始两指间距：取"逻辑屏短边 ÷ 5"（用户定稿）——1080x1920 的屏 → 216px。
    // 为什么按分辨率算：写死像素在小屏上会太远、大屏上又太近。
    double pinchInitialSpan(bool zoomIn = true) const;   // 放大用 短边/4，捏合用 短边/3
    QSizeF logicalSize() const;                            // 旋转后的逻辑屏尺寸（访客坐标系）
    void pinchUpdate(const QPointF &guestPt);
    void pinchEnd();
    // Ctrl+V 时把剪贴板里的图片推到手机相册（见 .cpp 里的“为什么”）。
    // 返回 true = 剪贴板里确实是图片、已发起发送（调用方据此拦掉这次按键）
    bool pushClipboardImage();
    static bool interceptDisabled();   // ANDRODESK_PASTE_IMG_INTERCEPT=0 → 不拦（老行为）
    int m_keyLog = 0;      // 按键日志抽稀计数
    // Ctrl+V 被“发图”拦下之后，要把配对的 keyUp 也吞掉（否则 App 收到孤立抬起）
    bool m_swallowVUp = false;
    // 双指捏合状态（Ctrl+拖动 / 触控板缩放共用）
    bool m_pinchOn = false;
    bool m_pinchPending = false;    // 按下了但还没滑够阈值：此时一个事件都不发（避免"起点太近"）
    QPointF m_pinchPendingAt;       // 按下点（等它来决定从哪儿开始）
    // 方案 2：第一个"手指"（Ctrl 第一次点击设定的锚点）
    bool m_hasAnchor = false;
    bool m_anchorPinching = false;   // 方案 2 正在拖动第二根手指
    bool m_dragPinch = false;        // 方案 3（老款）：Ctrl+拖动，一指跟鼠标＋另一指镜像
    QPointF m_anchorGuest;
    // 方案 1（Ctrl+滚轮）状态
    bool m_wpOn = false;
    QPointF m_wpCenter;
    double m_wpSpan = 0.0;
    double m_wpTarget = 0.0;
    double m_wpAngle = 0.0;
    QTimer *m_wpTimer = nullptr;       // 16ms 补间
    QTimer *m_wpIdle = nullptr;        // 250ms 无滚轮 → 收尾
    double m_wpSpeed = 1.0;            // 最近滚轮速度（格/事件）的滑动平均：越快补间步子越大
    double m_wpBurstStart = 0.0;       // 本轮起手间距（目标 = 它 × m_wpFactor，避免逐格连乘叠加）
    double m_wpFactor = 1.0;           // 本轮累计倍率
    double m_wpBaseAngle = 0.0;        // 本轮基准角度（固定竖直，不再随机）
    QPointF m_wpStartPos;              // 本轮起手时的鼠标位置（方向取的"起点→当前位置"）
    double m_wpAngleOffset = 0.0;      // 相对竖直基准的偏移（限幅 ±15°）
    double m_wpMaxRadius = 4096.0;     // 沿当前方向允许的最大半径（保证两指在屏内）
    QPointF m_pinchCenter;        // 两指中点（guest 逻辑坐标）
    QPointF m_pinchDownGuest;     // 按下点（guest 逻辑坐标）
    QPointF m_pinchP0, m_pinchP1;  // 两指当前位置（p1 是 p0 关于 pinch 中心的镜像）
    double m_pinchSpan = 0.0;      // 当前两指间距
    // 半径基线：开始那一刻的半径 + 之后"指针离中心距离的增量"。
    // 直接用"指针到中心的绝对距离"会在起手瞬间把间距从初始值砸到很小
    // （实测：初始 216 → 第一条 MOVE 掉到 56，观感就是"先捏合再分开"）。
    double m_pinchBaseRadius = 0.0;
    double m_pinchStartDist = 0.0;
    double m_pinchSentSpan = -1;  // 上一次真正下发的间距（去重用：一样的值不重发）
    qint64 m_pinchLastMoveMs = 0; // MOVE 节流（≤60Hz；否则设备侧会把高频事件合批/丢帧）
    qint64 m_pinchDownMs = 0;     // 按下时刻（downTime 必须全程一致）
    QTimer *m_pinchIdleTimer = nullptr;   // 触控板缩放手势没有"结束"事件，靠静默超时收尾

    void injectDown(const QPointF &gp);
    void injectMove(const QPointF &gp);
    void injectUp(const QPointF &gp);
    // ---- 鼠标三档的按下/抬起共用入口（Touch 走触摸、Sdk 走 MOUSE、Uhid 走 UMOUSE）----
    void mouseButtonDown(Qt::MouseButton b, const QPointF &gp, bool shift);
    void mouseButtonUp(Qt::MouseButton b, const QPointF &gp);
    static int buttonBit(Qt::MouseButton b);          // Qt 位 == Android/HID 位（left=1..x2=16）
    static int buttonSlot(Qt::MouseButton b);         // 0..4：绑定键状态槽位
    // 真鼠标相对模式：捕获指针 + 隐藏光标 + 每帧回中，否则指针会跑出窗口后再也收不到事件
    void beginRelativeCapture(const char *why);
    void endRelativeCapture(const char *why);
    void sendRelative(int dx, int dy, double vwheel, double hwheel);
    void applyWindowStateUi();
    void paintPlaceholder(QPainter &p, const QRectF &vis);
    void paintHandle(QPainter &p, const QRectF &vis);
    void ui_softShadowLocal(QPainter &p, const QRectF &vis, double r) const;
    void ui_vGradientLocal(QPainter &p, const QRectF &vis) const;
    static Qt::CursorShape cursorFor(Edge e);

    QRectF m_handle;
    DeviceSession *m_session = nullptr;
    int m_winId = -1;
    AppEntry m_app;
    Ui m_ui;

    QImage m_frame;              // 最近一帧（与解码器缓冲共享，宿主线程内使用）
    qint64 m_frameArrivalNs = 0; // 这一帧字节到达主机的单调时钟时刻（延迟统计用）
    double m_frameWireMs = -1;   // 设备编码完成 → 主机收到
    int m_rot = 0;             // 纹理旋转 = 设备侧 display.getRotation()（0..3）；绘画时用 painter 变换转
    int m_displayRot = 0;      // 设备侧 display.getRotation()（0..3），用于窗口长宽互换
    // 旋转防震汇（兜底）：2 秒内抖 4 次就冻结 1.5 秒
    int m_rotFlips = 0;
    qint64 m_rotFirstFlipMs = 0;
    qint64 m_rotGuardUntilMs = 0;
    double m_zoomPct = 0;      // 缩放不变量（0 = 尚未设定）
    QTimer *m_geomTimer = nullptr;   // 窗口尺寸变化去抖
    // 缩放自己改窗口时置 true：那次 resize 不能当成"用户拖窗口"再去改分辨率，
    // 否则缩放一挪就把虚拟屏重建一次（原始逻辑里缩放根本不碰分辨率）。
    bool m_skipGeomOnce = false;
    int m_loggedRot = -1;
    bool m_suspended = false;
    bool m_remoteReady = false;
    QString m_status;            // 占位态文案（等首帧 / 失败原因）
    QTimer *m_geomSaveTimer = nullptr;   // 位置/大小存盘去抖（拖动过程中别狂写配置文件）
    bool m_geoFrozen = false;            // 退出流程中冻结存盘（见 pauseGeometrySaving）
    QString m_badge;

    // guest 手势状态
    enum class Gesture { Idle, Press, Drag };
    Gesture m_gesture = Gesture::Idle;
    qint64 m_downMs = 0;
    qint64 m_lastMoveMs = 0;
    QPointF m_lastGuestPt;
    QPointF m_dragStartGlobal;
    bool m_moveHandedToWm = false;
};

} // namespace ad
