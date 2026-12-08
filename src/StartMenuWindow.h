// StartMenuWindow —— 开始菜单是一个**独立的顶层窗口**（不是画在宿主画布上的面板）。
//
// 行为（用户确认的默认）：无边框、透明圆角、失焦自动隐藏；
// 位置暂时锚在屏幕左下角（系统面板上方），等接了 X11 的"系统菜单矩形"事件后
// 平移到系统开始菜单右侧即可 —— StartMenu::setAnchor() 已经把这个抽象出来了。
#pragma once

#include "AppTypes.h"
#include "StartMenu.h"
#include "Ui.h"

#include <QTimer>
#include <QWidget>

namespace ad {

class StartMenuWindow : public QWidget {
    Q_OBJECT
public:
    explicit StartMenuWindow(QObject *parent = nullptr);

    void setDevices(const QStringList &names);
    void setEntries(const QList<CatalogEntry> *entries);
    // 设备屏幕状态（「屏幕 开/关」开关显示的就是它）
    void setScreenState(bool known, bool on);
    // 受控端状态文字（「受控端 运行中 / 未启动·点击拉起 / 缺 dex」）
    void setAgentState(const QString &text, bool warn) { m_view.setAgentState(text, warn); update(); }
    // 当前选中的设备标签（Shell 侧换了活跃设备后同步高亮）
    void setTabIndex(int index);
    void toggle();
    void openAt(const QPoint &globalBottomLeft, bool takeFocus = true);
    void closeMenu(const char *reason);
    // 调试：合成一次输入法事件（组字 → 提交），用来验证"输入法路径"本身是否通。
    // 为什么需要它：xdotool 走 XTEST，fcitx5 会忽略合成按键，自动化测不了真组字。
    void debugImeInput(const QString &text);
    bool menuVisible() const { return isVisible(); }
    // 跟随系统菜单弹出时置 true：这种“陪伴”模式下失焦不应自动收起
    // （焦点本来就在系统菜单/guest 窗口那边，我们自己抢了又丢会被判成“用户点走了”）。
    bool followMode() const { return m_followMode; }
    // 用户是否真的在我们菜单里动过手/打过字。跟随模式下判断"系统菜单关了要不要收我们"
    // 不能用 hasFocus：菜单窗口可能是自动开着的（或 WM 给了焦点），那不代表用户在用。
    bool userEngaged() const { return m_userEngaged; }
    // "用户正在用这个菜单"：鼠标压在菜单上（或贴着它附近），或者刚刚有过点击/滚轮/打字。
    // 跟随模式下系统菜单一关就收我们的，会把"正要操作"的那次交互打断 —— 用这个判据兜住。
    bool holdsOpen() const;
    // 跟随模式：把被系统菜单 grab 吞掉的那次点击补放一次（同坐标）。返回是否补放
    bool replayClickIfMissed(const QPoint &globalPos);
    // 跟随模式下系统菜单的 grab 会把滚轮吃掉，只能由 Shell 从 XI2 raw 事件转发进来
    void scrollBySteps(double steps);

signals:
    void launchRequested(const ad::AppEntry &app);
    void deviceChosen(int index);
    // 用户点了「屏幕 开/关」：wantOff=true 表示请求灭屏（参数是“现在是否已经亮着”的反义）
    void screenToggleRequested(bool wantOff);
    // 点了设备行那个 ⟳：重新读设备/应用/屏态
    void refreshRequested();
    // 点了「受控端」状态条：请 Shell 给每台设备重新下发手机端受控端
    void agentStartRequested();

protected:
    void paintEvent(QPaintEvent *e) override;
    void mousePressEvent(QMouseEvent *e) override;
    void mouseMoveEvent(QMouseEvent *e) override;
    void wheelEvent(QWheelEvent *e) override;
    void keyPressEvent(QKeyEvent *e) override;
    // 输入法（fcitx/ibus）：自定义绘制的搜索框必须自己实现这两个，否则打不了中文
    void inputMethodEvent(QInputMethodEvent *e) override;
    QVariant inputMethodQuery(Qt::InputMethodQuery q) const override;
    void focusInEvent(QFocusEvent *e) override;
    void focusOutEvent(QFocusEvent *e) override;
    void showEvent(QShowEvent *e) override;

private:
    void rebuild();
    void noteInput();                 // 记录"用户刚动过"
    void handlePressAt(const QPointF &local);   // 按下处理（真实事件与补放共用）
    void launchRow(int row);
    void afterQueryChanged(const char *why);
    QPoint defaultAnchor() const;

    StartMenu m_view;
    Ui m_ui;
    QList<CatalogEntry> m_entries;     // 当前设备的条目（视图持有指针，所以必须比 view 活得久）
    int m_caret = 0;
    QTimer *m_caretTimer = nullptr;
    bool m_followMode = false;        // 跟随系统菜单弹出（不抢焦点、不失焦自收）
    bool m_userEngaged = false;       // 用户在菜单里点过/打过字
    qint64 m_lastInputMs = 0;         // 最后一次交互时刻（ms）
    qint64 m_lastPressMs = 0;         // 最后一次真的收到鼠标按下（ms）
};

} // namespace ad
