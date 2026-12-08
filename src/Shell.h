// Shell —— 无窗口的控制器：adb 会话、应用目录、开始菜单窗口、guest 窗口工厂。
//
// 为什么不再有"宿主全屏画布"：桌面端每个 App 是一个独立的系统窗口，窗口栈/z-order/
// 焦点/最小化/任务栏都归系统 WM，我们只需要"造窗口 + 画 chrome + 搬画面 + 搬输入"。
// Shell 因此只剩三件事：管连接、管目录、造窗口。
#pragma once

#include "AdbBridge.h"
#include "AppCatalog.h"
#include "AppTypes.h"
#include "DeviceSession.h"
#include "GuestWindow.h"
#include "SettingsPanel.h"
#include "StartMenuWindow.h"
#include "SystemMenuWatcher.h"

#include <QHash>
#include <QIcon>
#include <QSet>
#include <QObject>
#include <QStringList>

class QTimer;
class QProcess;

class QSystemTrayIcon;
class QAction;

namespace ad {

class Shell : public QObject {
    Q_OBJECT
public:
    // 角色决定这个进程干什么：
    //   Controller    = 控制进程：adb、设备会话、开始菜单、托盘，**不再自己建窗口**
    //   WindowProcess = 窗口进程：只承载**一个** App 的窗口（它自己连设备、自己注入输入）
    //
    // 为什么必须拆进程：Cinnamon 的 ShellWindowTracker 在 wm_class 找不到对应 .desktop 时
    // 会退到 pid / client-leader 分组 —— 同进程的窗口必然被归成同一个 Shell.App，
    // 于是所有 App 挤在同一个任务栏图标下。逐窗口换 WM_CLASS、换私有 leader 都试过，无效。
    // （实测日志：`window:5630|n=2|name=androdesk-com.android.browser`）
    // 用户不想改系统任务栏设置，所以只能一窗口一进程。
    enum class Role { Controller, WindowProcess };
    Shell(AdbBridge *adb, Role role = Role::Controller, QObject *parent = nullptr);
    ~Shell() override;

    // 子进程入口：只为本 App 开一个窗口，不建菜单/托盘，不轮询设备
    void startWindowProcess(const AppEntry &app, int winId, int ctlPort, int vidPort);

    void spawn(const AppEntry &app);
    // 调试：给某个 App 的窗口子进程发一条命令（suspend/activate/fullscreen/stopapp/panel）
    void debugChildCommand(const QString &pkg, const QString &cmd);
    // 调试：剪贴板两个方向（不依赖窗口）
    void debugClipSet(const QString &text);
    void debugClipGet();
    // 调试：模拟"这台设备被拔了"（走与真实拔线完全相同的清理路径）
    void debugSimulateUnplug(const QString &serial);
    void openSettingsFor(GuestWindow *w);       // 标题栏箭头 → 本窗口设置面板
    void destroyWindow(GuestWindow *w);         // 停止 App：设备侧已 STOP，这里删窗口与索引
    void debugTriggerFollow();       // 回归验证：走一遍"量系统菜单 → 贴右侧弹出"
    void setAutoSpawn(bool on) { m_autostarted = m_autostarted || !on; m_autoSpawnEnabled = on; }
    void spawn(const QString &pkg, const QString &activity, const QString &serial,
               int userId = 0, const QString &title = QString());
    void toggleMenu(const char *why = "other");
    void setFollowSystemMenu(bool on);
    void setFollowTakeFocus(bool on) { m_followTakeFocus = on; }
    bool followSystemMenu() const { return m_followEnabled; }
    void menuType(const QString &query);
    void debugImeInput(const QString &text);   // 冒烟：合成输入法提交（验证中文输入路径）   // 回归验证：在菜单里搜索（走真实按键分支）
    // 回归验证：a 秒挂起最近一个窗口、b 秒恢复。断言点是"不重建虚拟屏、不重新 am start、
    // 帧计数不清零"（挂起语义的核心就是这三条）。
    void debugSuspendCycle(int aSec, int bSec);
    GuestWindow *lastWindow() const;
    void wireSystemMenuFollow();
    void showOurMenuBeside(const QRect &systemMenuRect);
    void closeFollowMenu(const char *reason);
    QPoint followPos(const QRect &systemMenuRect) const;

    void setActiveDevice(const QString &serial);
    // 设备屏幕：读状态（dumpsys display）/ 灭亮（设备侧 POWER）
    void refreshScreenState();
    void toggleDeviceScreen(bool wantOff);
    // 手动刷新：重读设备列表 + 应用目录 + 屏幕状态（托盘/菜单/Alt+R 都走这里）
    void rescanDevices();
    // 手机端受控端（androdesk-server）：给每台设备重新下发。
    // 手机重启 / 新插一台 / 受控端崩了都靠它 —— 否则 PC 端只有 adb，连不上设备的 27100。
    void startDeviceAgent();
    // 全局快捷键（scrcpy 对齐）：Alt+O 灭屏、Alt+Shift+O 亮屏、Alt+F 当前窗口全屏
    bool eventFilter(QObject *obj, QEvent *e) override;
    QString activeDevice() const { return m_activeSerial; }
    QStringList devices() const { return m_serialOrder; }
    int windowCount() const;
    QStringList grabWindows(const QString &dir) const;      // 回归截图：每个窗口各存一张

signals:
    void ready();

private:
    Role m_role = Role::Controller;
    // 控制进程里的子进程表（key 与 m_windows 同一套：serial|pkg@user）
    QHash<QString, QProcess *> m_procs;
    // "复用子进程"时登记的待重拉意图：子进程如果是僵尸（收到 activate 但无窗口就会自杀），
    // 就在它的 finished 回调里用这里存的 AppEntry 重新 spawn，用户那一下点击才不会白点。
    QHash<QString, AppEntry> m_respawn;
    bool m_childSpawned = false;
    int m_childWinId = 0;        // 窗口子进程用的 winId（由控制进程分配，跨进程稳定）
    QIcon m_childIcon;           // 子进程拿到的 App 图标（开窗时就要带上，见 .wiki）
    bool m_iconRequested = false;
    int m_childMissPolls = 0;    // 子进程：连续多少次 5s 轮询都连不上设备（拔线自愈用）
    void spawnChildProcess(const AppEntry &app);
    // 子进程→控制进程 的必做命令（通过它的 stdin 写一行）
    void tell(const QString &key, const QString &cmd);
    // 主动收掉一个窗口子进程（设备拔线 / 变更设备时用）
    void killChild(const QString &key, const char *why);
    // 移除一台设备的全部资源（会话/子进程/应用目录/原生尺寸缓存）
    void dropDevice(const QString &serial);
    // 跨进程稳定的 winId：服务端的屏登记表是全局的（按 winId 索引），
    // 用 (设备|包|用户) 的哈希当 id → 同一个 App 重新打开会**复用**上次挂起的那块屏。
    static int winIdFor(const QString &key);
    void becomeWindowRole();
    // 剪贴板同步（主机 <-> 当前设备）：只在控制进程里接，见 .wiki/subsystems/clipboard.md
    void wireClipboard();
    bool m_clipSync = true;
    bool m_clipEcho = false;      // 防止"设备推送 → 写到本机 → 本机 dataChanged → 又推回设备"回环
    void onDevices(const QVector<DeviceInfo> &list);
    DeviceSession *ensureSession(const DeviceInfo &d);
    AppCatalog *catalogFor(const QString &serial) const;
    void refreshMenuEntries();
    void applyScreenState(bool known, bool on);   // 把状态同步给开始菜单/托盘菜单
    void queryScreenStateViaAdb();
    void updateAgentChip();                       // 受控端状态变化（去抖入口）
    void applyAgentChip();                        // 真正算文字并画到菜单
    QString m_lastAgentText;                      // 只在文字变化时打一行日志
    QTimer *m_agentDebounce = nullptr;
    qint64 m_agentDirtySince = 0;                // 兜底：dumpsys display 的 mScreenState
    void toggleFullscreenActive();                // Alt+F
    QString winKey(const QString &serial, const QString &pkg, int userId) const {
        return QStringLiteral("%1|%2@%3").arg(serial, pkg).arg(userId);
    }

    AdbBridge *m_adb = nullptr;
    QHash<QString, QSize> m_nativeSize;   // 竖屏序（w<h），来自 wm size
    QHash<QString, int> m_nativeDpi;      // 来自 wm density
    QSet<QString> m_nativeAsked;
    QHash<QString, DeviceSession *> m_sessions;
    // 设备"连续几次轮询都不在"的计数：USB 会偶发抖一下（adb 列表瞬间少一台），
    // 一缺席就拆窗口会把正在用的窗口炸掉（实测踩过）。连续 3 次（≈6s）才认定真拔了。
    QHash<QString, int> m_absentPolls;
    QHash<QString, AppCatalog *> m_catalogs;
    QHash<QString, GuestWindow *> m_windows;
    QStringList m_serialOrder;
    QString m_activeSerial;
    // `--dev` 在设备会话就绪前传入时先存这里，onDevices() 里再生效
    QString m_preferredSerial;
    StartMenuWindow *m_menu = nullptr;
    SettingsPanel *m_panel = nullptr;
    // 每 App 的显示档案（dpi / 显示模式）持久化在 ~/.config/androdesk/
    int profileDpi(const QString &serial, const QString &pkg, int userId) const;
    bool profileCover(const QString &serial, const QString &pkg, int userId) const;
    // 鼠标三档（0=触摸 1=注入鼠标 2=真鼠标）：老档案里存的是 bool（true=鼠标），读的时候要兼容
    int profileMouse(const QString &serial, const QString &pkg, int userId) const;
    // 键盘输入模式（per-app）：默认真键盘(uhid)；某些 App/输入法对 uhid 反应不同，可在设置里改成注入
    bool profileKeyUhid(const QString &serial, const QString &pkg, int userId) const;
    // 右键行为（per-app）：0=返回 1=穿透（RightClick 的数值），缺省 0 保住老手感
    int profileRight(const QString &serial, const QString &pkg, int userId) const;
    double profileZoom(const QString &serial, const QString &pkg, int userId) const;
    int profileQuality(const QString &serial, const QString &pkg, int userId) const;
    // 锁定分辨率（从 MacDesk 移植）：true = 虚拟屏恒为档案 W×H×dpi，拖窗口/全屏不再改分辨率。
    // 缺省 false（保持老行为：拖窗口 = 改分辨率），不让默认手感静默变化。
    bool profileStrict(const QString &serial, const QString &pkg, int userId) const;
    // 方向（per-app）：1=横屏 0=竖屏 -1=档案里从未存过（调用方退回“用帧尺寸推断”）。
    // 为什么要单独存：方向以前只是“把 VD 宽高对调”顺带写进 /w /h，面板只能用 fw>fh 猜，
    // 而“用户选了横屏”这个意图本身没有被记录。
    int profileOrient(const QString &serial, const QString &pkg, int userId) const;
    // 设置面板回填：把档案里的 dpi/画质/方向一起交给面板（不读回 = 面板永远显示默认值）
    void bindPanel(GuestWindow *w);
    int profileW(const QString &serial, const QString &pkg, int userId) const;
    // 新 App 的默认档案 = 这台设备的原生屏（`wm size`/`wm density`，竖屏序）。
    // 为什么要问设备：写死 720x1280@120 在 1080p 屏上既装不满也不像手机，
    // 而"手机 App 就该像手机"才是默认该有的样子；用户调过的值仍然按档案优先。
    void ensureNative(const QString &serial);
    QSize nativeSize(const QString &serial) const;
    int nativeDpi(const QString &serial) const;
    int profileH(const QString &serial, const QString &pkg, int userId) const;
    void saveProfile(const GuestWindow *w);
    // 唯一几何入口：按「VD = 内容槽位 ÷ 缩放」重算虚拟屏分辨率。
    // persist=true 时把 pct 记为该窗口的缩放不变量并写档案（拖窗口重算时传 false：缩放不变）。
    // 缩放（改窗口，不动分辨率）与 拖窗口（改分辨率，不动缩放）是两条独立路径
    void applyZoomGeometry(GuestWindow *t, double pct, bool persist);
    void resizeVdToSlot(GuestWindow *t);
    // 锁定分辨率开关：开了就立即把 VD 拉回档案（否则会停在"最后一次拖动算出来的分辨率"，
    // 锁定就没有基准）。关掉时什么都不用做 —— 下一次拖窗口会自然重算分辨率。
    void applyStrictRes(GuestWindow *t, bool on);
    QSystemTrayIcon *m_tray = nullptr;
    bool m_autostarted = false;
    bool m_autoSpawnEnabled = true;
    quint64 m_suspendProbe = 0;
    qint64 m_lastToggleMs = 0;
    int m_toggleBurst = 0;
    SystemMenuWatcher *m_follow = nullptr;
    bool m_followEnabled = true;
    bool m_followShown = false;
    bool m_followTakeFocus = false;
    qint64 m_lastFollowTrigger = 0;
    int m_followAttempt = 0;
    // 设备屏幕状态（当前活跃设备）：unknown 时菜单画“屏幕 ?”，不猜
    bool m_screenKnown = false;
    bool m_screenOn = true;
    int m_screenSource = 0;      // 0=未知 1=dumpsys 2=设备侧服务（最准，优先）
    qint64 m_lastScreenQueryMs = 0;
    QAction *m_screenAction = nullptr;   // 托盘菜单里的那一条（文字随状态变）
};

} // namespace ad
