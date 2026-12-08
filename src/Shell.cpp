#include "Shell.h"
#include "ProfileStore.h"

#include <functional>
#include <QHash>
#include <QVariant>

#include <QApplication>
#include <QDebug>
#include <QAction>

#include <cmath>
#include <QFile>
#include <QGuiApplication>
#include <QScreen>
#include <QCursor>
#include <QKeyEvent>
#include <QMenu>
#include <QSettings>
#include <QSystemTrayIcon>
#include <QDateTime>
#include <QTimer>
#include <QPointer>
#include <QProcess>
#include <QSocketNotifier>
#include <QStandardPaths>
#include <QClipboard>
#include <QDir>

namespace ad {

// 窗口化默认虚拟屏档案（P4 会改成 per-app 持久化档案）
// 新 App 的默认档案（用户定：1080×1920 @420dpi、默认缩放 50%）
// 50% 下窗口内容区正好 540×960，1080 高的桌面装得下，不会一开窗就被夹成 42%。
static constexpr int kVdW = 1080;
static constexpr int kVdH = 1920;
static constexpr int kVdDpi = 420;
static constexpr double kDefaultZoom = 50.0;

static QSettings globalStore();      // 全局设置（定义在下面，ctor 里要用到）

// 给一个 App 写 .desktop 条目 + 图标文件。
//
// 为什么要写这个文件：Cinnamon 的 ShellWindowTracker 先用 **WM_CLASS** 去
// `~/.local/share/applications/<wm_class>.desktop` 找应用；找不到就造一个
// "window-backed app"（实测名字就是 wm_class 本身），任务栏图标只能退回通用图标。
// 所以要让任务栏显示 App 自己的图标/名字，就得让 wm_class 命中一个真实的 .desktop。
// NoDisplay=true 的作用：别把我们这些"认脸用"的条目塞进系统开始菜单。
static void writeDesktopEntry(const QString &pkg, const QString &label, const QByteArray &png) {
    // ★ 文件名必须是 WM_CLASS 的**规范形**：Cinnamon/GNOME 的
    //   shell_app_system_get_id_from_wmclass() 会把不属于 [A-Za-z0-9-_] 的字符
    //   一律换成 '-'（所以 `androdesk-com.android.settings` → `androdesk-com-android-settings`）。
    //   先前按原样（带点）命名，文件写对了也永远匹配不上 —— 实测任务栏继续用通用图标。
    QString canon = QStringLiteral("androdesk-") + pkg;
    canon.replace(QLatin1Char('.'), QLatin1Char('-'));
    const QString base = QStringLiteral("androdesk-") + pkg;   // 真实 WM_CLASS
    const QString dataDir =
        QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation);
    if (dataDir.isEmpty()) return;
    QDir().mkpath(dataDir + QStringLiteral("/applications"));
    const QString iconDir = dataDir + QStringLiteral("/androdesk/icons");
    QDir().mkpath(iconDir);

    QString iconPath;
    if (!png.isEmpty()) {
        iconPath = iconDir + QLatin1Char('/') + pkg + QStringLiteral(".png");
        QFile f(iconPath);
        if (f.open(QIODevice::WriteOnly)) {
            f.write(png);
            f.close();
        } else {
            qWarning().noquote() << QStringLiteral("写图标失败 %1").arg(iconPath);
            iconPath.clear();
        }
    }
    // 文件名必须**正好等于** WM_CLASS（Cinnamon 按这个查表）
    const QString deskPath = dataDir + QStringLiteral("/applications/") + canon
                             + QStringLiteral(".desktop");
    QFile f(deskPath);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        qWarning().noquote() << QStringLiteral("写 .desktop 失败 %1").arg(deskPath);
        return;
    }
    QString body = QStringLiteral(
        "[Desktop Entry]\n"
        "Type=Application\n"
        "Name=%1\n"
        "Comment=androdesk 托管的 Android App（自动生成，仅用于任务栏认脸）\n"
        "Exec=/bin/true\n"
        "Terminal=false\n"
        "NoDisplay=true\n"
        "StartupWMClass=%2\n")
        .arg(label.isEmpty() ? pkg : label, base);
    if (!iconPath.isEmpty()) body += QStringLiteral("Icon=%1\n").arg(iconPath);
    f.write(body.toUtf8());
    f.close();
    qInfo().noquote() << QStringLiteral("已写 .desktop 条目 %1（名字=%2 图标=%3）")
                             .arg(deskPath, label.isEmpty() ? pkg : label,
                                  iconPath.isEmpty() ? QStringLiteral("无") : iconPath);
}

Shell::Shell(AdbBridge *adb, Role role, QObject *parent) : QObject(parent), m_adb(adb), m_role(role) {
    // 窗口子进程不需要开始菜单/托盘/跟随系统菜单/设备轮询：
    // 它们会用 adb 和全局资源打做一团（多个进程各自轮询设备、各自拉服务会互相坏），
    // 而一个 App 窗口也用不上这些。
    if (m_role == Role::WindowProcess) {
        qInfo() << "窗口子进程模式：不建菜单/托盘，不轮询设备";
        return;
    }
    m_menu = new StartMenuWindow(this);
    connect(m_menu, &StartMenuWindow::launchRequested, this, [this](const AppEntry &raw) {
        AppEntry a = raw;
        if (a.deviceSerial.isEmpty()) a.deviceSerial = m_activeSerial;
        spawn(a);
        m_menu->closeMenu("launch");
    });
    connect(m_menu, &StartMenuWindow::deviceChosen, this, [this](int index) {
        if (index >= 0 && index < m_serialOrder.size()) {
            setActiveDevice(m_serialOrder[index]);
            refreshScreenState();      // 换了设备就重读它的屏幕状态（每台设备不一样）
        }
    });
    connect(m_menu, &StartMenuWindow::screenToggleRequested, this,
            [this](bool wantOff) { toggleDeviceScreen(wantOff); });
    connect(m_menu, &StartMenuWindow::refreshRequested, this, [this] { rescanDevices(); });
    connect(m_menu, &StartMenuWindow::agentStartRequested, this, [this] { startDeviceAgent(); });

    // 全局快捷键：多个窗口（guest/菜单）都能生效，所以装在 qApp 上而不是某个 widget 上
    qApp->installEventFilter(this);

    // 菜单开着的时候每 5s 回读一次屏幕状态：用户可能用手机电源键自己灭/亮了屏，
    // 我们那个开关不能一直显示旧值（菜单没开就不查，避免无意义地刷 adb）。
    auto *screenPoll = new QTimer(this);
    screenPoll->setInterval(5000);
    connect(screenPoll, &QTimer::timeout, this, [this] {
        if (m_menu->menuVisible()) refreshScreenState();
    });
    screenPoll->start();

    wireSystemMenuFollow();
    wireClipboard();

    if (m_adb) {
        connect(m_adb, &AdbBridge::devicesChanged, this, &Shell::onDevices);
        onDevices(m_adb->devices());
    }

    // 托盘：没有宿主窗口的情况下，这就是唯一的常驻入口
    if (QSystemTrayIcon::isSystemTrayAvailable()) {
        m_tray = new QSystemTrayIcon(this);
        QMenu *m = new QMenu();
        m->addAction(QStringLiteral("打开开始菜单"), this, [this] { toggleMenu("tray-menu"); });
        // 屏幕状态也放这里一份：菜单没弹出时也能一眼看到/一键改
        m_screenAction = m->addAction(QStringLiteral("设备屏幕：…"), this, [this] {
            toggleDeviceScreen(m_screenOn);
        });
        connect(m, &QMenu::aboutToShow, this, [this] { refreshScreenState(); });
        m->addAction(QStringLiteral("刷新设备（Alt+R）"), this, [this] { rescanDevices(); });
        m->addAction(QStringLiteral("启动手机受控端"), this, [this] { startDeviceAgent(); });
        m->addSeparator();
        // 滚轮方向：默认跟 scrcpy/Windows 一致（滚轮上 = 内容往上翻），勾上就反过来
        wheel::setNatural(globalStore().value(QStringLiteral("wheel_natural"), false).toBool());
        QAction *nat = m->addAction(QStringLiteral("反转滚轮方向（自然滚动）"));
        nat->setCheckable(true);
        nat->setChecked(wheel::natural());
        connect(nat, &QAction::toggled, this, [](bool on) {
            wheel::setNatural(on);
            globalStore().setValue(QStringLiteral("wheel_natural"), on);
            qInfo().noquote() << QStringLiteral("滚轮方向 wheel_natural=%1").arg(on);
        });
        qInfo().noquote() << QStringLiteral("滚轮方向 wheel_natural=%1（默认标准）")
                                 .arg(wheel::natural());
        m->addSeparator();
        // 剪贴板同步开关：默认开（和 scrcpy 的 clipboard_autosync 一致）。
        // 关掉的理由通常只有一个：某些 ROM 会把后台读剪贴板弹成"xx 正在读取剪贴板"。
        QAction *clipAct = m->addAction(QStringLiteral("剪贴板同步（主机 ⇄ 手机）"));
        clipAct->setCheckable(true);
        clipAct->setChecked(globalStore().value(QStringLiteral("clip_sync"), true).toBool());
        connect(clipAct, &QAction::toggled, this, [this, clipAct](bool on) {
            m_clipSync = on;
            globalStore().setValue(QStringLiteral("clip_sync"), on);
            if (!on) clipAct->setText(QStringLiteral("剪贴板同步（已关闭）"));
            else clipAct->setText(QStringLiteral("剪贴板同步（主机 ⇄ 手机）"));
            qInfo().noquote() << QStringLiteral("clip 同步 clip_sync=%1").arg(on ? 1 : 0);
        });
        if (!clipAct->isChecked()) clipAct->setText(QStringLiteral("剪贴板同步（已关闭）"));
        // 捏合手势总开关（**系统级**，不是 per-App）：两个入口都用它
        //   ① Ctrl + 滚轮：以鼠标位置为中心的步进捏合（路径带随机抖动）
        //   ② Ctrl 点第一处设起点，再 Ctrl 在第二处按住拖动
        // 每次起手势时窗口会现读一次 app.conf，所以改完立刻对已开窗口生效。
        QAction *pinchAct = m->addAction(QStringLiteral("捏合手势（Ctrl+滚轮 / Ctrl 两点）"));
        pinchAct->setCheckable(true);
        pinchAct->setChecked(globalStore().value(QStringLiteral("pinch_enabled"), true).toBool());
        connect(pinchAct, &QAction::toggled, this, [this, pinchAct](bool on) {
            globalStore().setValue(QStringLiteral("pinch_enabled"), on);
            pinchAct->setText(on ? QStringLiteral("捏合手势（Ctrl+滚轮 / Ctrl 两点）")
                                 : QStringLiteral("捏合手势（已关闭）"));
            qInfo().noquote() << QStringLiteral("捏合手势 pinch_enabled=%1").arg(on ? 1 : 0);
        });
        if (!pinchAct->isChecked()) pinchAct->setText(QStringLiteral("捏合手势（已关闭）"));
        m->addSeparator();
        m->addAction(QStringLiteral("退出"), qApp, &QApplication::quit);
        m_tray->setContextMenu(m);
        m_tray->setIcon(QIcon(QStringLiteral(":/androdesk")));
        m_tray->setToolTip(QStringLiteral("androdesk"));
        connect(m_tray, &QSystemTrayIcon::activated, this,
                [this](QSystemTrayIcon::ActivationReason r) {
                    if (r == QSystemTrayIcon::Trigger || r == QSystemTrayIcon::DoubleClick) {
                        toggleMenu("tray-click");
                    }
                });
        m_tray->show();
        qInfo() << "tray icon available=true";
    } else {
        qInfo() << "tray icon available=false（该桌面不支持状态栏图标）";
    }
}

Shell::~Shell() = default;

// ---- 跟随本机系统开始菜单（方案 C） ----------------------------------------------
// Cinnamon 的菜单不是 X 窗口，只能旁听 Super 键 / 面板按钮点击，再用像素验证它真的开了，
// 顺带量出它的右边界，把我们的菜单贴到右侧。
// 剪贴板同步：主机 QClipboard ⇄ 当前设备剪贴板。
//
// 为什么放在控制进程而不是窗口子进程：剪贴板是**全局**的，跟具体窗口无关；
// 控制进程手里有一条常驻 ctl 连接，正好当唯一通道。多个窗口进程各接一份会互相回环。
void Shell::wireClipboard() {
    m_clipSync = globalStore().value(QStringLiteral("clip_sync"), true).toBool();
    auto *cb = QGuiApplication::clipboard();
    if (!cb) {
        qInfo() << "clip 本机没有剪贴板，跳过同步";
        return;
    }
    connect(cb, &QClipboard::dataChanged, this, [this] {
        if (!m_clipSync || m_clipEcho) return;
        const QString t = QGuiApplication::clipboard()->text();
        if (t.isEmpty()) return;
        DeviceSession *s = m_sessions.value(m_activeSerial);
        if (!s || !s->connected()) return;
        s->setDeviceClipboard(t);
    });
    qInfo().noquote() << QStringLiteral("clip 同步 clip_sync=%1（设备→主机 / 主机→设备 双向）")
                             .arg(m_clipSync ? 1 : 0);
}

void Shell::wireSystemMenuFollow() {
    m_follow = new SystemMenuWatcher(this);
    if (!m_follow->valid()) {
        qWarning() << "跟随系统菜单不可用（X11/XI2 初始化失败），保留托盘与把手入口";
        return;
    }
    m_follow->start();

    // 结论来自双基线对账（不是"按了 Super 就猜开了"）：开→弹我们，关→收我们。
    connect(m_follow, &SystemMenuWatcher::menuOpened, this, [this](const QRect &r) {
        if (!m_followEnabled) {
            qInfo() << "跟随系统菜单：已关闭（--no-follow），只记日志";
            return;
        }
        if (m_followShown) {
            // 已经弹着了：不重复 open（会打断用户正在做的事），但如果系统菜单换了位置就跟着挪
            const QPoint p = followPos(r);
            if (m_menu->pos() != p) {
                qInfo().noquote() << QStringLiteral("跟随：系统菜单位置变了 → 我们跟到 %1,%2")
                                         .arg(p.x()).arg(p.y());
                m_menu->move(p);
            }
            return;
        }
        showOurMenuBeside(r);
    });
    connect(m_follow, &SystemMenuWatcher::menuClosed, this, [this] {
        if (!m_followShown) return;
        // 系统菜单一关就把我们收掉，会把"手正伸过去"的那次交互打断（用户实际感受就是
        // "一操作菜单就没了"）。所以只要鼠标在我们菜单上/附近、或者刚操作过，就先留着，
        // 交给看门狗：等人真的走开、且安静下来再收。
        if (m_menu->isVisible() && (m_menu->holdsOpen() || m_menu->userEngaged())) {
            qInfo() << "跟随：系统菜单关了，但鼠标在菜单上/附近或刚操作过 → 保留，等操作结束";
            return;
        }
        closeFollowMenu("system-menu-closed");
    });
    auto hint = [this](const char *why) {
        if (!m_followEnabled) return;
        // raw 事件会重复上报（master + slave 各一次），200ms 内只当一次提示
        const qint64 now = QDateTime::currentMSecsSinceEpoch();
        if (now - m_lastFollowTrigger < 200) return;
        m_lastFollowTrigger = now;
        qInfo().noquote() << QStringLiteral("跟随系统菜单：收到 %1，立即对账").arg(why);
        m_follow->tickNow();
    };
    connect(m_follow, &SystemMenuWatcher::superReleased, this, [hint] { hint("super_released"); });
    connect(m_follow, &SystemMenuWatcher::menuButtonClicked, this,
            [hint] { hint("menu_button_click"); });
    // 看门狗（200ms）：两件事
    //   ① 我们的菜单被关掉（点外面 / Esc / 启动应用）→ 复位跟随状态、取消列排除
    //   ② 系统菜单已经关了、人也不在菜单附近了 → 这时才收我们的（等操作完成）
    QTimer *poll = new QTimer(this);
    poll->setInterval(200);
    connect(poll, &QTimer::timeout, this, [this] {
        if (!m_follow || !m_followShown) return;
        if (!m_menu->isVisible()) {
            m_followShown = false;
            m_follow->setIgnoreFromX(-1);
            qInfo() << "跟随：我们的菜单已收起，取消采样列排除";
            return;
        }
        if (!m_follow->systemMenuOpen() && !m_menu->holdsOpen()) {
            closeFollowMenu("follow-idle");
        }
    });
    poll->start();

    // 系统菜单开着时有全局 pointer grab：落在我们菜单上的**点击和滚轮都到不了我们的窗口**。
    // XI2 raw 事件是设备层的，grab 挡不住，所以这两条一律从 raw 转发：
    //   · 滚轮 → 我们菜单自己滚（否则"菜单滚不动"）
    //   · 左键 → 若我们没有真的收到过按下（grab 吞了），按同一坐标补放一次（否则"点哪都像点了第一行"）
    connect(m_follow, &SystemMenuWatcher::rawWheel, this,
            [this](const QPoint &pos, int steps) {
                if (!m_menu->isVisible()) return;
                if (!m_menu->rect().contains(m_menu->mapFromGlobal(pos))) return;
                qInfo().noquote() << QStringLiteral("跟随：raw 滚轮 %1 at %2,%3 → 我们菜单自己滚")
                                         .arg(steps).arg(pos.x()).arg(pos.y());
                m_menu->scrollBySteps(steps * 3.0);      // 3 行/格，手感接近系统菜单
            });
    connect(m_follow, &SystemMenuWatcher::rawClick, this, [this](const QPoint &pos) {
        if (!m_followShown || !m_menu->isVisible()) return;
        if (!m_menu->rect().contains(m_menu->mapFromGlobal(pos))) return;
        m_menu->replayClickIfMissed(pos);                 // 内部会判断"是不是真的没送到"
    });

    connect(m_follow, &SystemMenuWatcher::escapeReleased, this, [this] {
        if (m_followShown && !m_menu->hasFocus()) {
            m_menu->closeMenu("system-esc");
            m_followShown = false;
            m_follow->setPaused(false);
        }
    });
}

void Shell::debugTriggerFollow() {
    // 真实触发依赖"像素上真的出现了系统菜单"，自动化里先按下 Super 再调这里即可；
    // 这里只走 measure→show 那段，便于验证贴右侧与不抢焦点两个行为。
    const QRect m = m_follow ? m_follow->measureOpenMenu() : QRect();
    qInfo().noquote() << QStringLiteral("follow-test measure=%1").arg(m.isValid() ? QStringLiteral("%1x%2@%3,%4").arg(m.width()).arg(m.height()).arg(m.x()).arg(m.y()) : QStringLiteral("无效"));
    if (m.isValid()) showOurMenuBeside(m);
}

void Shell::setFollowSystemMenu(bool on) {
    m_followEnabled = on;
    if (!m_follow) return;
    if (on) {
        m_follow->start();
    } else {
        m_follow->stop();
        if (m_followShown) {
            m_menu->closeMenu("follow-off");
            m_followShown = false;
        }
    }
    qInfo().noquote() << QStringLiteral("跟随系统菜单=%1").arg(on);
}

void Shell::closeFollowMenu(const char *reason) {
    m_menu->closeMenu(reason);
    m_followShown = false;
    if (m_follow) m_follow->setIgnoreFromX(-1);
}

// 贴到系统菜单右侧的坐标（两者都贴底对齐）。抽出来是为了"已经在显示时跟着挪"复用同一套算法。
QPoint Shell::followPos(const QRect &systemMenuRect) const {
    QScreen *scr = QGuiApplication::primaryScreen();
    const QRect avail = scr ? scr->availableGeometry() : QRect(0, 0, 1920, 1080);
    int x = systemMenuRect.right() + 1 + int(8 * 1.4);      // 贴右侧，留一点缝
    if (x + m_menu->width() > avail.right()) {
        // 放不下就压到系统菜单上（靠右下对齐），保证不会被推出屏幕
        x = qMax(avail.left(), avail.right() - m_menu->width());
    }
    const int y = qMax(avail.top(), systemMenuRect.bottom() - m_menu->height() + int(14 * 1.4));
    return QPoint(x, y);
}

void Shell::showOurMenuBeside(const QRect &systemMenuRect) {
    refreshScreenState();      // 弹出前先读一次，避免显示上一个设备的旧状态
    const QPoint pos = followPos(systemMenuRect);
    const int x = pos.x(), y = pos.y();
    qInfo().noquote() << QStringLiteral("跟随系统菜单：系统菜单=%1x%2@%3,%4 → 我们贴到 %5,%6")
                             .arg(systemMenuRect.width()).arg(systemMenuRect.height())
                             .arg(systemMenuRect.x()).arg(systemMenuRect.y()).arg(x).arg(y);
    // 默认不抢焦点：抢了会把系统的菜单关掉，就谈不上"跟随"了。
    // --follow-take-focus 是给"就是想在我们的菜单里打字"的人留的口子。
    m_menu->openAt(QPoint(x, y), m_followTakeFocus);
    m_followShown = true;
    m_follow->setIgnoreFromX(m_menu->x());   // 我们占据的右侧列不再参与对账
}

void Shell::onDevices(const QVector<DeviceInfo> &list) {
    QVector<DeviceInfo> sorted = list;
    std::sort(sorted.begin(), sorted.end(), [](const DeviceInfo &a, const DeviceInfo &b) {
        const bool ae = a.serial.startsWith(QLatin1String("emulator"));
        const bool be = b.serial.startsWith(QLatin1String("emulator"));
        if (ae != be) return !ae;
        return a.serial < b.serial;
    });

    // ① 拔掉的设备：窗口/会话/应用目录/原生尺寸缓存全部收走。
    //    为什么要判 isEmpty：`adb devices` 偶尔会超时返回空，那不等于"所有设备都拔了"，
    //    按空列表清理会把正在用的窗口全炸掉（早期没判这条，adb server 重启时窗口全灭）。
    if (!sorted.isEmpty()) {
        QStringList gone;
        for (const QString &s : m_serialOrder) {
            bool still = false;
            // 设备还在列表里、但状态不是 device（offline / unauthorized / recovery）时，
            // 会话同样是死的：当缺席处理（一样走去抖），否则会留下一堆连着死会话的黑窗口。
            for (const DeviceInfo &d : sorted) {
                if (d.serial == s && d.online()) {
                    still = true;
                    break;
                }
            }
            if (still) {
                m_absentPolls.remove(s);
                continue;
            }
            const int n = m_absentPolls.value(s, 0) + 1;
            m_absentPolls.insert(s, n);
            qInfo().noquote() << QStringLiteral("设备暂缺 serial=%1（第 %2 次轮询，"
                                                "连续 3 次才拆窗口）")
                                     .arg(s).arg(n);
            if (n >= 3) gone << s;      // 去抖：USB 偶发抖动不能算真拔线
        }
        for (const QString &s : gone) dropDevice(s);
    }

    for (const auto &d : sorted) {
        if (!d.online()) continue;
        ensureSession(d);
    }

    // `--dev <serial>` 的延迟生效点（见 setActiveDevice）
    if (!m_preferredSerial.isEmpty() && m_sessions.contains(m_preferredSerial)) {
        m_activeSerial = m_preferredSerial;
        qInfo().noquote() << QStringLiteral("active device=%1（按 --dev 生效）")
                                 .arg(m_preferredSerial);
        m_preferredSerial.clear();
        m_screenKnown = false;
        refreshMenuEntries();
    }

    // ② 顺序/成员跟着 adb 列表走：插进来的会出现在列表里，拔掉的消失；
    //    非 online（unauthorized/offline）的也留着，标签上标出状态，用户才知道"为什么点不进去"。
    QStringList order;
    for (const auto &d : sorted) order << d.serial;
    if (!sorted.isEmpty() && order != m_serialOrder) {
        m_serialOrder = order;
        qInfo().noquote() << QStringLiteral("设备列表更新 n=%1 → [%2]")
                                 .arg(order.size()).arg(order.join(','));
    }

    QStringList names;
    for (const QString &s : m_serialOrder) {
        const DeviceInfo d = m_adb ? m_adb->device(s) : DeviceInfo();
        QString nm = d.model.isEmpty() ? s : d.model;
        if (!d.state.isEmpty() && d.state != QLatin1String("device"))
            nm += QStringLiteral("（%1）").arg(d.state);
        names << nm;
    }
    m_menu->setDevices(names);
    m_menu->setTabIndex(qMax(0, m_serialOrder.indexOf(m_activeSerial)));
    updateAgentChip();

    // 活跃设备没了（拔线/关掉）：换到还活着的第一台
    if (!m_activeSerial.isEmpty() && !m_sessions.contains(m_activeSerial)) {
        const QString old = m_activeSerial;
        m_activeSerial = m_serialOrder.isEmpty() ? QString() : m_serialOrder.first();
        m_screenSource = 0;
        m_screenKnown = false;
        applyScreenState(false, true);
        qInfo().noquote() << QStringLiteral("活跃设备切换 %1 → %2（原设备不可用）")
                                 .arg(old, m_activeSerial.isEmpty() ? QStringLiteral("无")
                                                                    : m_activeSerial);
        refreshScreenState();
    }
    refreshMenuEntries();

    if (!m_autostarted && !m_serialOrder.isEmpty() && m_autoSpawnEnabled) {
        m_autostarted = true;
        // 第一个 App 自动开起来：否则"程序启动了但屏幕上什么都没有"最难判断成没成功
        QTimer::singleShot(1200, this, [this] {
            AppEntry a;
            a.pkg = QStringLiteral("com.android.settings");
            a.activity = QStringLiteral(".Settings");
            a.label = QStringLiteral("设置");
            a.deviceSerial = m_activeSerial;
            spawn(a);
            // 开机把菜单弹出来（"程序起来了但屏幕上什么都没看到"最难判断成没成功）。
            // 注意：这里**不能**用 toggle()。系统菜单如果在我启动时就是开着的，跟随逻辑已经
            // 把我们的菜单弹出来了，toggle 会把它又关掉，并把跟随状态搞乱 —— 之后按 Super
            // 反而关掉系统菜单，用户看到的现象就是"我们的菜单出不来"（实测踩过）。
            if (!m_menu->menuVisible()) {
                refreshScreenState();     // 开机弹出前先把当前设备的屏幕状态读回来
                m_menu->openAt(QPoint(), true);
            } else {
                qInfo() << "开机弹菜单：跳过（我们的菜单已经显示，跟随系统菜单弹的）";
            }
        });
    }
}

// 手动刷新：设备列表 + 每台在线设备的应用目录 + 当前设备的屏幕状态。
// 为什么要连应用目录一起刷：插拔/重装/新建分身都不会触发我们的轮询，用户点"刷新"
// 的期望就是"现在把一切重新读一遍"。
// 一台设备被移除（拔线 / 变成 offline / 调试模拟）：把与它相关的**一切**收干净。
//
// 一窗口一进程之后这一步尤其重要：窗口不在本进程里，光清 m_windows / m_sessions
// 只会留下"连着死会话的孤儿进程 + 永远黑着的窗口 + 任务栏上摘不掉的图标"。
void Shell::dropDevice(const QString &s) {
        // ① 一窗口一进程：窗口在**子进程**里，控制进程的 m_windows 是空的，
        //    所以必须显式把该设备的子进程终止 —— 否则会留下一堆连着死会话、
        //    永远黑着、还占着任务栏图标的窗口（拔线后最明显的"没有措施"）。
        int killed = 0;
        for (const QString &k : m_procs.keys()) {
            if (!k.startsWith(s + QLatin1Char('|'))) continue;
            killChild(k, "device-gone");
            ++killed;
        }
        // ② 再收本进程里可能存在的窗口（兼容旧行为/将来若有内建窗口）
        const QList<QString> keys = m_windows.keys();
        int closed = 0;
        for (const QString &k : keys) {
            GuestWindow *w = m_windows.value(k);
            if (w && w->app().deviceSerial == s) {
                destroyWindow(w);
                ++closed;
            }
        }
        if (DeviceSession *sess = m_sessions.take(s)) {
            sess->stop();
            sess->deleteLater();
        }
        if (AppCatalog *cat = m_catalogs.take(s)) cat->deleteLater();
        m_nativeSize.remove(s);
        m_nativeDpi.remove(s);
        m_nativeAsked.remove(s);
        m_absentPolls.remove(s);
        m_serialOrder.removeAll(s);
        qInfo().noquote() << QStringLiteral("设备已拔出 serial=%1（收走窗口 %2 个 / 子进程 %3 个）")
                                 .arg(s).arg(closed).arg(killed);
}

void Shell::rescanDevices() {
    qInfo() << "手动刷新：设备列表 + 应用目录 + 屏幕状态";
    if (m_adb) m_adb->refreshDevicesNow();
    for (DeviceSession *s : m_sessions) {
        if (!s || !s->connected()) continue;
        s->requestUsers();
        s->requestApps(0);
    }
    refreshScreenState();
}

DeviceSession *Shell::ensureSession(const DeviceInfo &d) {
    if (DeviceSession *s = m_sessions.value(d.serial)) {
        // 会话已存在不代表健康：拔插后 adb forward 会被系统清掉，而这个会话
        // 只要没"连续 3 次缺席"就不会被销毁 → 它会永远停在未连接状态（旧 bug：
        // 开窗口只看到"等首帧…"，日志里也什么都没有）。这里每轮轮询顺手拉一把。
        s->healthCheck();
        return s;
    }
    auto *s = new DeviceSession(m_adb, d, m_sessions.size(), this);
    m_sessions.insert(d.serial, s);
    m_serialOrder.push_back(d.serial);
    if (m_activeSerial.isEmpty()) m_activeSerial = d.serial;

    connect(s, &DeviceSession::clipboardFromDevice, this, [this, d](const QString &text) {
        if (text.isEmpty()) return;
        auto *cb = QGuiApplication::clipboard();
        if (!cb) return;
        if (cb->text() == text) return;          // 内容一样就别折腾
        m_clipEcho = true;                       // 我们写的这次不要又推回设备
        cb->setText(text);
        m_clipEcho = false;
        qInfo().noquote() << QStringLiteral("clip 设备→主机已写入本机剪贴板 serial=%1 len=%2")
                                 .arg(d.serial).arg(text.size());
    });
    connect(s, &DeviceSession::readyChanged, this, [this, d](bool ready) {
        qInfo().noquote() << QStringLiteral("session ready=%1 serial=%2").arg(ready).arg(d.serial);
        if (ready) {
            ensureNative(d.serial);
            refreshMenuEntries();
        }
        updateAgentChip();
    });
    connect(s, &DeviceSession::serverState, this,
            [this](const QString &serial, bool alive, const QString &note) {
                qInfo().noquote()
                    << QStringLiteral("受控端状态 serial=%1 alive=%2%3")
                           .arg(serial).arg(alive)
                           .arg(note.isEmpty() ? QString() : QStringLiteral(" note=%1").arg(note));
                updateAgentChip();
            });
    s->start();

    // 屏态回复：on/off 以设备侧服务为准；unknown 说明它从没设过 → 退回 dumpsys
    connect(s, &DeviceSession::screenPowerState, this,
            [this, serial = d.serial](const QString &state) {
                if (serial != m_activeSerial) return;
                if (state == QLatin1String("on") || state == QLatin1String("off")) {
                    m_screenSource = 2;
                    applyScreenState(true, state == QLatin1String("on"));
                } else {
                    m_screenSource = 0;
                    queryScreenStateViaAdb();
                }
            });

    auto *cat = new AppCatalog(this);
    cat->attach(s);
    m_catalogs.insert(d.serial, cat);
    connect(cat, &AppCatalog::updated, this, [this] { refreshMenuEntries(); });

    qInfo().noquote() << QStringLiteral("device session 建立 serial=%1 active=%2")
                             .arg(d.serial, m_activeSerial);
    return s;
}

AppCatalog *Shell::catalogFor(const QString &serial) const {
    return m_catalogs.value(serial);
}

void Shell::startDeviceAgent() {
    if (m_sessions.isEmpty()) {
        qWarning().noquote() << QStringLiteral("受控端：没有在线设备（先插 USB / 开 adb 调试）");
        updateAgentChip();
        return;
    }
    for (auto it = m_sessions.begin(); it != m_sessions.end(); ++it) {
        it.value()->restartServer();
    }
    qInfo().noquote() << QStringLiteral("受控端：已对 %1 台设备发起重新下发").arg(m_sessions.size());
    updateAgentChip();
    // 1.5s 后回头看一眼（重启后 ctl/vid 会自己重连，这里只是把菜单文字刷新到最新状态）
    QTimer::singleShot(1500, this, [this] { updateAgentChip(); });
}

void Shell::updateAgentChip() {
    // ★ 2026-11-25：状态文字去抖。重连时 readyChanged/serverState 会连发好几十次，
    //   直接刷 UI 会让菜单上那一条疯狂闪烁（用户报"这里一直在刷新状态"）。
    //   策略：静默 1.2s 后应用一次；如果一直不停变化，最多攒 2.5s 也应用一次。
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (m_agentDirtySince == 0) m_agentDirtySince = now;
    if (now - m_agentDirtySince >= 2500) {
        applyAgentChip();
        return;
    }
    if (!m_agentDebounce) {
        m_agentDebounce = new QTimer(this);
        m_agentDebounce->setSingleShot(true);
        connect(m_agentDebounce, &QTimer::timeout, this, [this] { applyAgentChip(); });
    }
    m_agentDebounce->start(1200);
}

void Shell::applyAgentChip() {
    if (!m_menu) return;              // 窗口子进程没有菜单
    m_agentDirtySince = 0;
    if (m_agentDebounce) m_agentDebounce->stop();
    QString text;
    bool warn = false;
    if (m_serialOrder.isEmpty()) {
        text = QStringLiteral("受控端 无设备（插 USB）");
        warn = true;
    } else {
        int ready = 0;
        QString note;
        for (const QString &s : m_serialOrder) {
            DeviceSession *sess = m_sessions.value(s);
            if (!sess) continue;
            if (sess->connected()) ++ready;
            else if (note.isEmpty()) note = sess->serverNote();
        }
        if (ready > 0) {
            text = ready >= m_serialOrder.size()
                       ? QStringLiteral("受控端 运行中")
                       : QStringLiteral("受控端 部分就绪 %1/%2").arg(ready).arg(m_serialOrder.size());
        } else if (!note.isEmpty()) {
            text = QStringLiteral("受控端 %1（点我重试）").arg(note);
            warn = true;
        } else {
            text = QStringLiteral("受控端 未启动（点我拉起）");
            warn = true;
        }
    }
    m_menu->setAgentState(text, warn);
    if (m_lastAgentText != text) {
        m_lastAgentText = text;
        qInfo().noquote() << QStringLiteral("受控端菜单 = %1（warn=%2）").arg(text).arg(warn);
    }
}

void Shell::refreshMenuEntries() {
    if (!m_menu) return;              // 窗口子进程没有菜单
    AppCatalog *cat = catalogFor(m_activeSerial);
    m_menu->setEntries(cat ? &cat->entries() : nullptr);
}

void Shell::setActiveDevice(const QString &serial) {
    if (serial.isEmpty() || serial == m_activeSerial) return;
    // 启动参数 `--dev` 会在 adb 探测出结果之前就调用到这里，那时 m_sessions 还是空的。
    // 旧写法直接 return（于是 --dev 形同虚设，多设备时总是打开第一台）。
    // 现在先记下来，等设备会话建好再应用。
    if (!m_sessions.contains(serial)) {
        m_preferredSerial = serial;
        qInfo().noquote() << QStringLiteral("active device=%1（尚无会话，待设备就绪后生效）")
                                 .arg(serial);
        return;
    }
    m_activeSerial = serial;
    qInfo().noquote() << QStringLiteral("active device=%1").arg(serial);
    m_screenSource = 0;          // 换了设备，旧设备的屏态不能继续沿用
    m_screenKnown = false;
    applyScreenState(false, true);
    refreshMenuEntries();
    refreshScreenState();
}

// ---------------------------------------------------------------- 设备屏幕
//
// 两个方向都是“scrcpy 语义”：
//   · 读：adb shell dumpsys display 的 mScreenState（ON/OFF/DOZE）—— 不需要设备侧改动；
//   · 写：必须由设备侧服务反射 SurfaceControl.setDisplayPowerMode。
//     因为 `input keyevent 223`（SLEEP）会真的把设备送进 doze，虚拟屏合成也跟着停，
//     画面就卡死了；而 setDisplayPowerMode 只改面板电源，DisplayManager 侧仍是 ON。
void Shell::refreshScreenState() {
    if (m_activeSerial.isEmpty()) return;
    m_lastScreenQueryMs = QDateTime::currentMSecsSinceEpoch();
    // 先问设备侧服务：它记得自己把面板设成了什么。为什么要以它为准：
    // SurfaceControl.setDisplayPowerMode 只改面板电源，dumpsys 的 mScreenState 仍然是 ON
    // （实测小米 A17），拿 dumpsys 当唯一依据会让开关“灭了又自己变回开”。
    if (DeviceSession *s = m_sessions.value(m_activeSerial)) {
        if (s->connected()) {
            s->requestScreenPowerState();
            return;
        }
    }
    queryScreenStateViaAdb();
}

void Shell::queryScreenStateViaAdb() {
    if (!m_adb || m_activeSerial.isEmpty() || m_screenSource == 2) return;
    const QString serial = m_activeSerial;
    m_adb->asyncShell(serial,
                      QStringLiteral("dumpsys display | grep -m1 mScreenState="),
                      [this, serial](const AdbResult &r) {
                          if (serial != m_activeSerial) return;   // 期间切了设备，丢掉旧结果
                          if (m_screenSource == 2) return;        // 服务已给出准确值，dumpsys 不算数
                          const QString out = r.out.trimmed();
                          const int i = out.indexOf(QLatin1String("mScreenState="));
                          if (i < 0) {
                              qWarning().noquote()
                                      << QStringLiteral("屏幕状态读不到 serial=%1 out=%2")
                                             .arg(serial, out.left(120));
                              applyScreenState(false, true);
                              return;
                          }
                          // "mScreenState=ON" → 取 '=' 后面那一段（到空白/行尾为止）
                          QString state = out.mid(i + 13).trimmed();
                          for (int k = 0; k < state.size(); ++k) {
                              if (state.at(k).isSpace()) {
                                  state.truncate(k);
                                  break;
                              }
                          }
                          const bool on = state.startsWith(QLatin1String("ON"));
                          qInfo().noquote() << QStringLiteral("屏幕状态(dumpsys) serial=%1 state=%2 on=%3")
                                                  .arg(serial, state).arg(on);
                          m_screenSource = 1;
                          applyScreenState(true, on);
                      });
}

void Shell::applyScreenState(bool known, bool on) {
    m_screenKnown = known;
    m_screenOn = on;
    if (m_menu) m_menu->setScreenState(known, on);
    if (m_screenAction) {
        m_screenAction->setText(
                !known ? QStringLiteral("设备屏幕：未知（点一下切换）")
                       : (on ? QStringLiteral("设备屏幕：开（点一下灭屏）")
                             : QStringLiteral("设备屏幕：关（点一下亮屏）")));
    }
}

void Shell::toggleDeviceScreen(bool wantOff) {
    DeviceSession *s = m_sessions.value(m_activeSerial);
    if (!s) {
        qWarning().noquote() << QStringLiteral("屏幕开关：设备未就绪 serial=%1").arg(m_activeSerial);
        return;
    }
    qInfo().noquote() << QStringLiteral("屏幕开关 serial=%1 → %2（快捷键/菜单）")
                                 .arg(m_activeSerial, wantOff ? QStringLiteral("off")
                                                             : QStringLiteral("on"));
    s->setScreenPower(!wantOff);
    // 设备侧生效要几十毫秒，回读一次状态给 UI（失败了也会打日志，不会静默）
    QTimer::singleShot(500, this, [this] { refreshScreenState(); });
}

void Shell::toggleFullscreenActive() {
    // 焦点在哪个 guest 窗口就管哪个；焦点落在菜单/托盘上时退而求其次用最近一个窗口
    GuestWindow *w = qobject_cast<GuestWindow *>(QApplication::activeWindow());
    if (!w) w = lastWindow();
    if (!w) {
        // 窗口子进程模式：窗口在别的进程里，控制进程只能"广播"给唯一那个子进程
        // （多开时无法知道焦点在哪 —— 系统 WM 的焦点查询不在本进程内）。
        if (!m_procs.isEmpty()) {
            const QString only = (m_procs.size() == 1) ? m_procs.constBegin().key() : QString();
            if (only.isEmpty()) {
                qInfo() << "全屏切换：多个窗口子进程，无法判断焦点 → 跳过";
                return;
            }
            tell(only, "fullscreen");
            qInfo().noquote() << QStringLiteral("全屏切换（Alt+F）→ 转给子进程 key=%1").arg(only);
            return;
        }
        qInfo() << "全屏切换：没有窗口";
        return;
    }
    const bool fs = (w->windowState() & Qt::WindowFullScreen) != 0;
    if (fs) w->showNormal();
    else w->showFullScreen();
    w->raise();
    qInfo().noquote() << QStringLiteral("全屏切换（Alt+F）→ %1")
                                 .arg(fs ? QStringLiteral("退出全屏") : QStringLiteral("全屏"));
}

// 全局快捷键（与 scrcpy 对齐）：
//   Alt+O        灭屏       Alt+Shift+O  亮屏       Alt+F  当前窗口全屏
// 为什么用事件过滤器而不是 QShortcut：QShortcut 只在所属窗口有焦点时生效，
// 而这里焦点可能在任意 guest 窗口、开始菜单或托盘上。
// 只认“Alt + 字母”（不带 Ctrl/Meta），避开与 App 自己的组合键冲突。
bool Shell::eventFilter(QObject *obj, QEvent *e) {
    if (e->type() != QEvent::KeyPress) return QObject::eventFilter(obj, e);
    auto *ke = static_cast<QKeyEvent *>(e);
    const Qt::KeyboardModifiers mods = ke->modifiers();
    // 宿主自己用的组合键集中在这里（装在 qApp 上），这样 GuestWindow 可以**无脑转发**其余按键。
    // 之前把"带 Ctrl 就不转发"写在 GuestWindow 里，代价是 App 收不到 Ctrl+A/C/V/Z。
    if (mods.testFlag(Qt::ControlModifier)) {
        if (mods.testFlag(Qt::AltModifier) && ke->key() == Qt::Key_N) {
            toggleMenu("hotkey");                       // Ctrl+Alt+N：开/关开始菜单
            return true;
        }
        if (!mods.testFlag(Qt::AltModifier) && ke->key() == Qt::Key_W) {
            GuestWindow *w = qobject_cast<GuestWindow *>(QApplication::activeWindow());
            if (!w) w = lastWindow();
            if (w) {
                qInfo().noquote() << QStringLiteral("hotkey Ctrl+W → 挂起窗口 win=%1").arg(w->winId());
                w->suspendRemote();
            }
            return true;
        }
    }
    if (!mods.testFlag(Qt::AltModifier)) return QObject::eventFilter(obj, e);
    if (mods.testFlag(Qt::ControlModifier) || mods.testFlag(Qt::MetaModifier))
        return QObject::eventFilter(obj, e);
    if (ke->key() == Qt::Key_O) {
        const bool wantOn = mods.testFlag(Qt::ShiftModifier);
        toggleDeviceScreen(!wantOn);      // Alt+O 灭、Alt+Shift+O 亮
        return true;                     // 吞掉：别把 Alt+O 当成 App 的按键发下去
    }
    if (ke->key() == Qt::Key_F) {
        toggleFullscreenActive();
        return true;
    }
    if (ke->key() == Qt::Key_R) {
        rescanDevices();      // Alt+R：插拔设备后手动刷新
        return true;
    }
    return QObject::eventFilter(obj, e);
}

void Shell::spawn(const QString &pkg, const QString &activity, const QString &serial, int userId,
                  const QString &title) {
    AppEntry a;
    a.pkg = pkg;
    a.activity = activity;
    a.userId = userId;
    a.deviceSerial = serial;
    a.label = title.isEmpty() ? pkg : title;
    if (AppCatalog *cat = catalogFor(serial)) {
        const CatalogEntry *ce = cat->find(pkg, userId);
        if (ce) {
            a.label = ce->app.label;
            a.activity = ce->app.activity;
        }
    }
    spawn(a);
}

void Shell::spawn(const AppEntry &app) {
    const QString serial = app.deviceSerial;
    // 控制进程不自己建窗口：每个 App 一个**独立进程**（各自 pid → 各自任务栏图标）。
    if (m_role == Role::Controller) {
        spawnChildProcess(app);
        return;
    }
    DeviceSession *s = m_sessions.value(serial);
    if (!s) {
        qWarning().noquote() << QStringLiteral("spawn 失败：没有设备会话 serial=%1 pkg=%2")
                                    .arg(serial, app.pkg);
        return;
    }
    const QString key = winKey(serial, app.pkg, app.userId);
    if (GuestWindow *existing = m_windows.value(key)) {
        // 同一个 App 再点一次：优先恢复已经挂起的那个窗口（进程和虚拟屏都还在）
        existing->resumeRemote();
        qInfo().noquote() << QStringLiteral("spawn 复用已有窗口 win=%1 pkg=%2")
                                 .arg(existing->winId()).arg(app.pkg);
        return;
    }

    const int dpi = profileDpi(serial, app.pkg, app.userId);
    const int pw = profileW(serial, app.pkg, app.userId);
    const int ph = profileH(serial, app.pkg, app.userId);
    // 方向（照 MacDesk 三档）：/orient = -1 自动（跟随 App）、0 竖屏、1 横屏。
    // 注意：**不再根据它交换 VD 宽高** —— 方向现在由平台旋转锁控制（ROT 命令），
    // VD 尺寸只由档案 /w /h 决定。建屏后立即下发一次（-1 也发：
    // MacDesk 里特意强调“只解 free 不清 default，方向会钉在上一次锁住的值上”）。
    const int orientMode = profileOrient(serial, app.pkg, app.userId);
    const int winId = (m_role == Role::WindowProcess && m_childWinId > 0)
        ? s->openWindowAs(m_childWinId, pw, ph, dpi, app.pkg, app.activity, app.userId)
        : s->openWindow(pw, ph, dpi, app.pkg, app.activity, app.userId);
    s->setRotationMode(winId, orientMode);
    qInfo().noquote() << QStringLiteral("方向恢复 win=%1 mode=%2（%3）")
                             .arg(winId).arg(orientMode)
                             .arg(orientMode < 0 ? QStringLiteral("自动") :
                                  (orientMode == 0 ? QStringLiteral("竖屏") : QStringLiteral("横屏")));
    auto *w = new GuestWindow(s, winId, app);
    w->setCover(profileCover(serial, app.pkg, app.userId));
    // 锁定分辨率：开 — 之后拖窗口/全屏都不会再改虚拟屏分辨率（VD 恒为档案）
    w->setStrictRes(profileStrict(serial, app.pkg, app.userId));
    // 鼠标档位：默认 0（触摸）—— 不改变现有 App 的手感；真鼠标/注入鼠标按档案恢复。
    w->setMouseMode(static_cast<MouseMode>(profileMouse(serial, app.pkg, app.userId)));
    w->setKeyUhid(profileKeyUhid(serial, app.pkg, app.userId));
    // 右键行为：档案里没存过就是 0 = 返回（不改老手感）
    w->setRightClick(static_cast<RightClick>(profileRight(serial, app.pkg, app.userId)));
    // 出生几何：窗口 = VD × 缩放（VD 尺寸从档案读，不用等首帧）；没存过缩放按默认 50%
    {
        const double z = profileZoom(serial, app.pkg, app.userId);
        w->sizeWindowForZoom(z > 0 ? z : kDefaultZoom, pw, ph);
    }
    // 档案里的画质：一开窗就下发（设备侧只是 setParameters，不会重建编码器）
    if (const int q = profileQuality(serial, app.pkg, app.userId); q != 1) {
        static const int kbps[3] = {4000, 10000, 20000};
        static const int fps[3] = {30, 60, 60};
        s->setParams(winId, kbps[qBound(0, q, 2)], fps[qBound(0, q, 2)]);
    }
    if (AppCatalog *cat = catalogFor(serial)) {
        if (const CatalogEntry *ce = cat->find(app.pkg, app.userId)) w->setAppIcon(ce->icon);
    } else if (!m_childIcon.isNull()) {
        // 窗口子进程：图标是自己问设备要来的（没有 AppCatalog）
        w->setAppIcon(m_childIcon);
    }
    if (m_role == Role::WindowProcess) {
        // 窗口已经 map 过了：再刷一次 WM_CLASS 让 Cinnamon 重新解析 App
        // （首次打开时它 map 那一刻可能还没索引到我们刚写的 .desktop 条目）。
        QPointer<GuestWindow> gw(w);
        QTimer::singleShot(600, this, [gw] {
            if (gw) gw->refreshWmClass();
        });
    }
    w->setAttribute(Qt::WA_DeleteOnClose, false);
    m_windows.insert(key, w);

    connect(s, &DeviceSession::frameReady, w, [w, winId](int id) {
        if (id == winId) {
            // 首帧到了 → 把"等首帧/失败原因"的占位文案清掉
            if (!w->property("ad_frame_seen").toBool()) {
                w->setProperty("ad_frame_seen", true);
                w->setStatusText(QString());
            }
            w->onFrameReady();
        }
    });
    connect(s, &DeviceSession::rotationChanged, w, [w, winId](int id, int rot) {
        if (id == winId) w->setRotation(rot);
    });
    // 拖边框/最大化/还原：窗口尺寸变了 → 缩放不变，改虚拟屏分辨率
    connect(w, &GuestWindow::contentGeometryChanged, this, [this](GuestWindow *t) {
        resizeVdToSlot(t);
    });
    connect(w, &GuestWindow::windowClosed, this, [this, key](GuestWindow *w2) {
        Q_UNUSED(w2);
        qInfo().noquote() << QStringLiteral("窗口关闭（挂起保留）key=%1").arg(key);
        if (m_panel && m_panel->target() == w2) m_panel->closePanel("target-closed");
        // 窗口子进程：窗口没了这个进程就没有存在意义（设备侧已 CLOSE 挂起，屏和 App 还在）。
        // 退出后任务栏图标也跟着消失 —— 这才是"关窗"该有的样子。
        if (m_role == Role::WindowProcess) {
            qInfo() << "窗口子进程：窗口已关闭（挂起）→ 退出进程";
            QTimer::singleShot(0, qApp, &QCoreApplication::quit);
        }
    });
    connect(w, &GuestWindow::requestGlobalMenu, this, [this] { toggleMenu("guest-handle"); });
    connect(w, &GuestWindow::requestSettings, this,
            [this](GuestWindow *g) { openSettingsFor(g); });

    // 恢复上次的窗口状态（位置/大小/最大化）。必须在 show() 之前：
    // 否则用户会看到窗口先出现在默认位置、再跳过去。
    // 没有存档就沿用上面按"档案 × 缩放"算出的默认几何。
    w->restoreSavedGeometry();
    w->show();
    w->raise();
    w->activateWindow();
    qInfo().noquote() << QStringLiteral("guest 窗口已显示 win=%1 serial=%2 pkg=%3 user=%4")
                             .arg(winId).arg(serial, app.pkg).arg(app.userId);

    // ---- 没画面时必须给出可读的原因（用户反馈："无法启动画面，也没有任何的错误提醒"）
    // 不在窗口里写提示的话，用户只能看到一个永远黑着的框，无法判断是没连上、
    // 服务端没起、还是 App 拒绝在副屏跑。
    if (!s->connected()) {
        w->setStatusText(s->serverAlive()
                             ? QStringLiteral("受控端已起但通道未连上，正在重连…")
                             : QStringLiteral("受控端未就绪：见开始菜单右上角「受控端」"));
        qWarning().noquote() << QStringLiteral(
                                      "spawn 时通道未就绪 win=%1 serial=%2 connected=%3 "
                                      "serverAlive=%4 note=%5")
                                      .arg(winId)
                                      .arg(serial)
                                      .arg(s->connected())
                                      .arg(s->serverAlive())
                                      .arg(s->serverNote());
    }
    // 8 秒还没首帧：把原因写进窗口，别再让用户猜
    QPointer<GuestWindow> guard(w);
    QTimer::singleShot(8000, this, [guard, serial, winId] {
        if (!guard || guard->property("ad_frame_seen").toBool()) return;
        // 两种情况都会走到这里，文案要能区分：
        //  · 受控端/转发掉了 → 看日志找人（会话自愈会自己恢复）
        //  · 设备侧画面静止（内容驱动的编码器在没内容变化时**不出帧**，例如 App 停在设置首页）
        //    → 点一下窗口就会重绘，出帧
        const QString text =
            QStringLiteral("还没收到画面：点一下窗口试试（设备侧画面静止时不出帧）\n"
                           "若一直这样，检查受控端是否在跑");
        guard->setStatusText(text);
        qWarning().noquote() << QStringLiteral("首帧超时 win=%1 serial=%2（窗口内已提示）")
                                        .arg(winId).arg(serial);
    });

    // ---- 冒烟：把设置面板每个按钮背后的处理器跑一遍（ANDRODESK_SMOKE=1）----
    // 桌面窗口多的时候按钮根本点不到（面板被别的程序压住），所以留一个不依赖鼠标、
    // 但走**完全相同的 Shell 槽函数**的入口，用来验证"某个按钮失效"是不是处理器的问题。
    qInfo().noquote() << QStringLiteral("spawn 完成检查 win=%1 SMOKE=%2")
                             .arg(winId).arg(QString::fromLocal8Bit(qgetenv("ANDRODESK_SMOKE")));
    if (qgetenv("ANDRODESK_SMOKE") == "1") {
        qInfo().noquote() << QStringLiteral("SMOKE armed win=%1").arg(winId);
        struct Step {
            int delayMs;
            const char *name;
            std::function<void()> run;
        };
        // m_panel 是懒创建的（只在 openSettingsFor 里 new），所以冒烟得先把它建起来，
        // 否则 emit 到空指针直接段错误（本人踩过：segfault at 8c）。
        const QList<Step> steps = {
            {1200, "open panel", [this, w] { openSettingsFor(w); }},
            // 分组折叠：显示组默认是收起的，所以第一下是展开（高度变大）、第二下才收起（高度变小）——
            // 两个方向都走一遍，尺寸日志对照看
            {1200, "分组 显示 → 展开", [this] {
                 m_panel->debugClick(SettingsPanel::DbgToggleGroup, 1);
             }},
            // 锁定分辨率（从 MacDesk 移植）：开 → 比例 16:10 → 关。
            // 开的时候应该看到 "VD 恒为档案 WxH，窗口只改显示缩放"；
            // 选比例后窗口跟着新比例重算；关了就回到“拖窗口改分辨率”。
            {1200, "锁定分辨率 → 开", [this] { m_panel->debugClick(SettingsPanel::DbgStrict1); }},
            {1500, "比例 → 16:10", [this] { m_panel->debugClick(SettingsPanel::DbgRatio, 1); }},
            // 锁定态下全屏/还原：窗口几何变了，但**虚拟屏分辨率不应该动**
            // （日志应该出现“锁定分辨率：VD 恒为档案”而不是 resizeWindow）
            {1800, "全屏（锁定态）", [this] {
                 emit m_panel->actionRequested(SettingsPanel::ActFullscreen);
             }},
            {1800, "还原（锁定态）", [this] {
                 emit m_panel->actionRequested(SettingsPanel::ActFullscreen);
             }},
            {1500, "锁定分辨率 → 关", [this] { m_panel->debugClick(SettingsPanel::DbgStrict0); }},
            {1200, "分组 显示 → 收起", [this] {
                 m_panel->debugClick(SettingsPanel::DbgToggleGroup, 1);
             }},
            // 右键两档：穿透（右侧）→ 返回（左侧），每步都会触发 archive 保存
            {900, "右键 → 穿透", [this] { m_panel->debugClick(SettingsPanel::DbgRight1); }},
            {900, "右键 → 返回", [this] { m_panel->debugClick(SettingsPanel::DbgRight0); }},
            // ---- 走真实 UI 命中路径（合成鼠标事件）----
            {900, "下拉：密度 → 展开", [this] { m_panel->debugClick(SettingsPanel::DbgDropDpi); }},
            {700, "下拉：密度 → 选 240", [this] {
                 m_panel->debugClick(SettingsPanel::DbgDpiItem, 3);   // kDpiPresets[3] = 240
             }},
            {1500, "滑条：密度", [this] { m_panel->debugClick(SettingsPanel::DbgDpiSlider); }},
            {1500, "下拉：缩放 → 展开", [this] { m_panel->debugClick(SettingsPanel::DbgDropZoom); }},
            {700, "下拉：缩放 → 选 150%", [this] {
                 m_panel->debugClick(SettingsPanel::DbgZoomItem, 4);  // kZoomPresets[4] = 150
             }},
            {1500, "滑条：缩放", [this] { m_panel->debugClick(SettingsPanel::DbgZoomSlider); }},
            {1800, "下拉：分辨率 → 展开", [this] { m_panel->debugClick(SettingsPanel::DbgDropRes); }},
            {700, "下拉：分辨率 → 选 1080x1920", [this] {
                 m_panel->debugClick(SettingsPanel::DbgResItem, 1);    // kResPresets[1]
             }},
            {1800, "1:1", [this] { emit m_panel->oneToOne(); }},
            {1800, "重启 App", [this] {
                 emit m_panel->actionRequested(SettingsPanel::ActRelaunch);
             }},
        };
        int at = 0;
        for (const Step &st : steps) {
            at += st.delayMs;
            const QString name = QString::fromUtf8(st.name);
            QTimer::singleShot(at, this, [this, w, name, run = st.run] {
                if (m_panel) {
                    bindPanel(w);
                }
                qInfo().noquote() << QStringLiteral("SMOKE → %1（panel=%2）")
                                         .arg(name).arg(m_panel ? 1 : 0);
                run();
            });
        }
    }
}

// ---------------------------------------------------------------- 窗口子进程

// 子进程的 winId：服务端的屏登记表是**全局**的（Main.SCREENS 按 winId 索引），
// 所以跨进程必须用稳定且各不相同的 id：
//  · 稳定 → 同一个 App 重新打开时服务端能 "OPEN 复用已有虚拟屏"（挂起的屏/进程还在）；
//  · 不同 → 两个 App 不会抢同一块屏（否则后开的会把先开的屏 release 掉）。
int Shell::winIdFor(const QString &key) {
    return 1 + int(qHash(key) & 0x0FFF);      // 1..4096，避开 0（多有保留意味）
}

// 窗口子进程：本进程只为本 App 开一个窗口。
void Shell::startWindowProcess(const AppEntry &app, int winId, int ctlPort, int vidPort) {
    m_childWinId = winId;
    m_activeSerial = app.deviceSerial;

    DeviceInfo dev;
    dev.serial = app.deviceSerial;
    dev.state = QStringLiteral("device");
    auto *s = new DeviceSession(m_adb, dev, 0, this);
    // 直连控制进程建好的转发端口（子进程不碰 adb forward / 设备端服务）
    s->connectExternal(ctlPort, vidPort);
    m_sessions.insert(app.deviceSerial, s);

    // 开窗的唯一入口：图标先就位（见下面为什么顺序重要）
    auto launchNow = [this, app]() {
        if (m_childSpawned) return;
        m_childSpawned = true;
        spawn(app);                        // 子进程里 spawn 就是“直接建窗口”
    };

    connect(s, &DeviceSession::readyChanged, this, [this, app, s, launchNow](bool ready) {
        qInfo().noquote() << QStringLiteral("子进程会话 ready=%1 serial=%2")
                                 .arg(ready).arg(app.deviceSerial);
        if (!ready || m_childSpawned || m_iconRequested) return;
        // ★ 为什么先要图标再开窗：
        //   Cinnamon 是在窗口 **map 那一刻**按 WM_CLASS 去找 .desktop（找不到就退回通用图标），
        //   图标/条目晚到就要靠重新写 WM_CLASS 才可能触发重新解析，很脆。
        //   所以这里先问设备要图标 → 写 .desktop + 图标文件 → 再开窗。
        //   这个进程里没有 AppCatalog（清单归控制进程），所以只能直接问设备要。
        m_iconRequested = true;
        s->requestIcon(app.pkg, 128);
        qInfo().noquote() << QStringLiteral("子进程：请求 App 图标 pkg=%1（拿到再开窗）").arg(app.pkg);
        // 兜底：图标链路出问题也不能永远不开窗
        QTimer::singleShot(800, this, launchNow);
    });
    connect(s, &DeviceSession::iconLoaded, this, [this, app, launchNow](const QString &pkg,
                                                                       const QByteArray &png) {
        if (pkg != app.pkg) return;
        if (png.isEmpty()) {
            qWarning().noquote() << QStringLiteral("子进程：图标为空 pkg=%1").arg(pkg);
        } else {
            QPixmap pm;
            if (pm.loadFromData(png)) {
                m_childIcon = QIcon(pm);
            } else {
                qWarning().noquote() << QStringLiteral("子进程：图标解码失败 pkg=%1 bytes=%2")
                                            .arg(pkg).arg(png.size());
            }
        }
        // 写 .desktop 条目（让 Cinnamon 能按 wm_class 认出这是"哪个 App"）+ 图标文件
        writeDesktopEntry(app.pkg, app.label, png);
        launchNow();
    });
    s->start();

    // 拔线自愈：设备拔掉后控制进程会 killChild 把我们收掉；但如果是 adb server 重启之类
    // 控制进程没察觉的情况，这里自己兜底 —— 连续 20s 连不上就退，别留一个永远黑着、
    // 还占着任务栏图标的窗口。
    auto *watchdog = new QTimer(this);
    watchdog->setInterval(5000);
    connect(watchdog, &QTimer::timeout, this, [this, s, app, watchdog] {
        if (!m_childSpawned) return;              // 还没开窗就跑（图标还没出现），别管
        if (s->connected()) {
            if (m_childMissPolls > 0)
                qInfo().noquote() << QStringLiteral("窗口子进程：设备重新连上，清空缺席计数 pkg=%1")
                                         .arg(app.pkg);
            m_childMissPolls = 0;
            return;
        }
        if (++m_childMissPolls < 4) return;       // 20s
        qWarning().noquote() << QStringLiteral(
                                     "窗口子进程：20s 连不上设备（多半已拔出）→ 退出 pkg=%1")
                                     .arg(app.pkg);
        watchdog->stop();
        if (GuestWindow *gw = m_windows.isEmpty() ? nullptr : *m_windows.begin())
            gw->pauseGeometrySaving();
        QTimer::singleShot(0, qApp, &QCoreApplication::quit);
    });
    watchdog->start();

    // 控制进程的命令走 stdin：activate / fullscreen / suspend / stopapp / panel
    auto *notifier = new QSocketNotifier(0, QSocketNotifier::Read, this);
    connect(notifier, &QSocketNotifier::activated, this, [this] {
        QFile in;
        if (!in.open(0, QIODevice::ReadOnly | QIODevice::Unbuffered)) return;
        const QByteArray line = in.readLine().trimmed();
        in.close();
        if (line.isEmpty()) {              // EOF：控制进程没了，子进程跟着退
            qInfo() << "窗口子进程：stdin 关闭（控制进程退出）→ 退出";
            // 先冻结窗口状态存档：退出过程中 WM 会取消最大化，别把用户的状态覆盖掉
            if (GuestWindow *gw = m_windows.isEmpty() ? nullptr : *m_windows.begin())
                gw->pauseGeometrySaving();
            QTimer::singleShot(0, qApp, &QCoreApplication::quit);
            return;
        }
        GuestWindow *w = m_windows.isEmpty() ? nullptr : *m_windows.begin();
        qInfo().noquote() << QStringLiteral("子进程收到命令 cmd=%1 win=%2")
                                 .arg(QString::fromUtf8(line))
                                 .arg(w ? w->winId() : -1);
        if (line == "activate") {
            if (w) {
                w->show(); w->raise(); w->activateWindow();
                if (w->suspended()) w->resumeRemote();
            } else {
                // 没有窗口的"僵尸子进程"绝不能把这次点击吞掉：直接退出。
                // 控制进程的 finished 回调会把它从 m_procs 摘掉并立刻重新 spawn（见 m_respawn）。
                qWarning() << "窗口子进程：收到 activate 但已无窗口 → 退出（让控制进程重新拉起）";
                QTimer::singleShot(0, qApp, &QCoreApplication::quit);
            }
        } else if (line == "fullscreen") {
            if (w) w->toggleMaximize();
        } else if (line == "panel") {
            if (w) openSettingsFor(w);
        } else if (line == "quit") {
            // 控制进程要求退出（设备拔线 / 关闭）：冻结窗口状态存盘后立刻退
            qInfo() << "窗口子进程：收到 quit → 退出";
            if (w) w->pauseGeometrySaving();
            QTimer::singleShot(0, qApp, &QCoreApplication::quit);
        } else if (line == "suspend") {
            if (w) w->close();             // 走 closeEvent → 挂起 → 本进程退出
        } else if (line == "fps") {
            // 诊断：这个窗口最近 1s 的真实帧率（0 = 帧断了）
            if (w && w->session()) {
                qInfo().noquote() << QStringLiteral("子进程帧统计 win=%1 fps=%2")
                                             .arg(w->winId())
                                             .arg(w->session()->frameFps(w->winId()), 0, 'f', 1);
            }
        } else if (line == "relaunch") {
            if (w && w->session()) w->session()->relaunch(w->winId());
        } else if (line == "stopapp") {
            if (w) { w->session()->stopWindow(w->winId()); QTimer::singleShot(0, qApp, &QCoreApplication::quit); }
        }
    });
}

// 控制进程：拉起一个窗口子进程（已存在同 App 的子进程则叫它自己弹出来）。
void Shell::debugSimulateUnplug(const QString &serial) {
    qInfo().noquote() << QStringLiteral("调试：模拟拔线 serial=%1（走真实清理路径）").arg(serial);
    dropDevice(serial);
    // 设备其实还插着：直接再走一遍 onDevices()，等价于"重新插上"时 adb 发来的那一次事件
    // （refreshDevicesNow() 不够：设备列表没变时 AdbBridge 不会发 devicesChanged）
    if (m_adb) onDevices(m_adb->devices());
}

void Shell::debugClipSet(const QString &text) {
    DeviceSession *s = m_sessions.value(m_activeSerial);
    if (!s) {
        qWarning() << "clip 调试：没有设备会话";
        return;
    }
    qInfo().noquote() << QStringLiteral("clip 调试 → 写设备剪贴板 serial=%1 len=%2")
                             .arg(m_activeSerial).arg(text.size());
    s->setDeviceClipboard(text);
}

void Shell::debugClipGet() {
    DeviceSession *s = m_sessions.value(m_activeSerial);
    if (!s) {
        qWarning() << "clip 调试：没有设备会话";
        return;
    }
    qInfo().noquote() << QStringLiteral("clip 调试 → 读设备剪贴板 serial=%1").arg(m_activeSerial);
    s->requestDeviceClipboard();
}

void Shell::debugChildCommand(const QString &pkg, const QString &cmd) {
    const QString key = winKey(m_activeSerial, pkg, 0);
    qInfo().noquote() << QStringLiteral("调试：给子进程发命令 key=%1 cmd=%2").arg(key, cmd);
    tell(key, cmd);
}

void Shell::spawnChildProcess(const AppEntry &app) {
    const QString serial = app.deviceSerial;
    DeviceSession *s = m_sessions.value(serial);
    if (!s) {
        qWarning().noquote() << QStringLiteral("spawn 失败：没有设备会话 serial=%1 pkg=%2")
                                    .arg(serial, app.pkg);
        return;
    }
    const QString key = winKey(serial, app.pkg, app.userId);
    if (QProcess *p = m_procs.value(key)) {
        if (p->state() == QProcess::Running) {
            // 复用之前先登记"重拉意图"：子进程若已是僵尸（收到 activate 却无窗口会自己退出，
            // 见子进程的 activate 分支），finished 回调据此立刻重新 spawn —— 用户这一下点击
            // 就不会白点。3s 后清掉意图，避免健康子进程的登记长期滞留。
            m_respawn.insert(key, app);
            QTimer::singleShot(3000, this, [this, key] { m_respawn.remove(key); });
            tell(key, "activate");
            qInfo().noquote() << QStringLiteral("spawn 复用已开的子进程 key=%1 pid=%2")
                                     .arg(key).arg(qint64(p->processId()));
            return;
        }
        m_procs.remove(key);
        p->deleteLater();
    }

    const int winId = winIdFor(key);
    // 类名带上 pkg：部分面板（XFCE/KDE）按 WM_CLASS 就能分出独立按钮；
    // Cinnamon 真正靠的还是 pid（一进程一窗口）。
    const QString cls = QStringLiteral("androdesk-%1").arg(app.pkg);
    const QString exe = QCoreApplication::applicationFilePath();
    QStringList args = {
        QStringLiteral("--window-role"),
        QStringLiteral("--dev"), serial,
        QStringLiteral("--child-pkg"), app.pkg,
        QStringLiteral("--child-act"), app.activity,
        QStringLiteral("--child-label"), app.label,
        QStringLiteral("--child-user"), QString::number(app.userId),
        QStringLiteral("--child-win"), QString::number(winId),
        QStringLiteral("--child-ctl"), QString::number(s->ctlPort()),
        QStringLiteral("--child-vid"), QString::number(s->vidPort()),
        QStringLiteral("-class"), cls,
    };
    auto *p = new QProcess(this);
    p->setProgram(exe);
    p->setArguments(args);
    // 子进程的 stdout/stderr 直接继承：日志还在同一个终端/日志文件里，不用另开一份
    // 子进程的 stdout/stderr 继承本进程；stdin 保持 ManagedInputChannel（tell() 要靠它写命令）
    p->setProcessChannelMode(QProcess::ForwardedChannels);
    m_procs.insert(key, p);
    connect(p, &QProcess::errorOccurred, this, [key, p](QProcess::ProcessError e) {
        qWarning().noquote() << QStringLiteral("窗口子进程启动失败 key=%1 err=%2(%3)")
                                    .arg(key).arg(int(e)).arg(p->errorString());
    });
    connect(p, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, key, p](int code, QProcess::ExitStatus st) {
                qInfo().noquote() << QStringLiteral("窗口子进程退出 key=%1 pid=%2 code=%3 st=%4")
                                         .arg(key).arg(qint64(p->processId())).arg(code)
                                         .arg(int(st));
                if (m_procs.value(key) == p) m_procs.remove(key);
                p->deleteLater();
                // 刚才那次"复用"其实踢到了僵尸子进程（它无窗口就自杀）→ 现在补一次真正的 spawn，
                // 否则用户这一下点击等于什么都没发生。
                if (m_respawn.contains(key)) {
                    const AppEntry again = m_respawn.take(key);
                    qInfo().noquote() << QStringLiteral("子进程已退出 → 立刻重新拉起 key=%1").arg(key);
                    QTimer::singleShot(0, this, [this, again] { spawnChildProcess(again); });
                }
            });
    const int ctlPort = s->ctlPort(), vidPort = s->vidPort();
    // 不 waitForStarted：主线程等最多 3s 会让整个桌面卡住（子进程冷启动要加载 Qt）。
    // 用 started 信号记 pid，失败走 errorOccurred。
    connect(p, &QProcess::started, this, [key, p, winId, ctlPort, vidPort, cls] {
        qInfo().noquote() << QStringLiteral(
                                 "拉起窗口子进程 key=%1 pid=%2 win=%3 ctl=%4 vid=%5 class=%6")
                                 .arg(key).arg(qint64(p->processId())).arg(winId)
                                 .arg(ctlPort).arg(vidPort).arg(cls);
    });
    p->start();
}

// 主动收掉一个窗口子进程（设备拔线 / 用户要求关闭）。
// 为什么先写 quit 再等：quit 会让子进程正常退出（能跑 WindowStateChange 冻结逻辑、
// 不会把我们刚存的窗口状态又覆盖掉）；超时才 terminate/kill。
void Shell::killChild(const QString &key, const char *why) {
    QProcess *p = m_procs.take(key);
    if (!p) return;
    qInfo().noquote() << QStringLiteral("终止窗口子进程 key=%1 pid=%2 why=%3")
                             .arg(key).arg(qint64(p->processId())).arg(QString::fromUtf8(why));
    if (p->state() == QProcess::Running) {
        p->write("quit\n");
        p->waitForBytesWritten(150);
        if (!p->waitForFinished(1200)) {
            p->terminate();
            if (!p->waitForFinished(800)) p->kill();
        }
    }
    p->deleteLater();
}

// 给某个子进程写一行命令（走它的 stdin；子进程退出后写会失败，直接忽略）
void Shell::tell(const QString &key, const QString &cmd) {
    QProcess *p = m_procs.value(key);
    if (!p || p->state() != QProcess::Running) return;
    p->write(cmd.toUtf8());
    p->write("\n");
    p->waitForBytesWritten(200);
}

void Shell::menuType(const QString &query) {    if (!m_menu->menuVisible()) toggleMenu();
    for (const QChar &ch : query) {
        QKeyEvent pe(QEvent::KeyPress, ch.toUpper().unicode(), Qt::NoModifier, QString(ch));
        QKeyEvent re(QEvent::KeyRelease, ch.toUpper().unicode(), Qt::NoModifier, QString(ch));
        QApplication::sendEvent(m_menu, &pe);
        QApplication::sendEvent(m_menu, &re);
    }
    QTimer::singleShot(400, m_menu, [this] {
        QKeyEvent pe(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier, QStringLiteral("\r"));
        QApplication::sendEvent(m_menu, &pe);
    });
}

void Shell::debugImeInput(const QString &text) {
    if (m_menu) m_menu->debugImeInput(text);
}

GuestWindow *Shell::lastWindow() const {
    GuestWindow *last = nullptr;
    for (GuestWindow *w : m_windows) {
        if (!w) continue;
        if (!last || w->winId() > last->winId()) last = w;
    }
    return last;
}

void Shell::debugSuspendCycle(int aSec, int bSec) {
    QTimer::singleShot(qMax(1, aSec) * 1000, this, [this] {
        GuestWindow *w = lastWindow();
        if (!w) {
            qWarning() << "suspend cycle: 没有窗口";
            return;
        }
        m_suspendProbe = w->winId() >= 0 && m_sessions.value(w->app().deviceSerial)
                                 ? m_sessions.value(w->app().deviceSerial)->frameCount(w->winId())
                                 : 0;
        qInfo().noquote() << QStringLiteral("suspend probe win=%1 frames_before=%2")
                                 .arg(w->winId()).arg(m_suspendProbe);
        w->suspendRemote();
    });
    QTimer::singleShot(qMax(2, bSec) * 1000, this, [this] {
        GuestWindow *w = lastWindow();
        if (!w) return;
        const quint64 after = m_sessions.value(w->app().deviceSerial)
                                  ? m_sessions.value(w->app().deviceSerial)->frameCount(w->winId())
                                  : 0;
        qInfo().noquote() << QStringLiteral("suspend probe win=%1 frames_before=%2 frames_now=%3 "
                                           "same_process=1")
                                 .arg(w->winId()).arg(m_suspendProbe).arg(after);
        w->resumeRemote();
    });
}

// ---------------- 窗口设置面板 ----------------

// 注意：QSettings 一定要显式写 org/app。默认构造会按 QApplication::applicationName 分文件，
// 而窗口创建过程中曾经临时改过 appName → 配置读到了另一个文件（实测 cover 就是这么丢的：
// 存档在 A 文件、读档读 B 文件）。显式指定之后与 appName 完全解耦。
static QSettings profileStore() {
    return QSettings(QStringLiteral("androdesk"), QStringLiteral("profiles"));
}

// 全局（不是 per-app）设置的存储：目前只有滚轮方向
static QSettings globalStore() {
    return QSettings(QStringLiteral("androdesk"), QStringLiteral("app"));
}

// 问一次设备原生分辨率/密度（异步，缓存）。取不到就退回 kVd* 常量。
void Shell::ensureNative(const QString &serial) {
    if (serial.isEmpty() || !m_adb || m_nativeAsked.contains(serial)) return;
    m_nativeAsked.insert(serial);
    m_adb->asyncShell(serial, QStringLiteral("wm size; wm density"),
                      [this, serial](const AdbResult &r) {
        if (!r.ok) {
            qWarning().noquote() << QStringLiteral("原生屏查询失败 serial=%1 %2")
                                        .arg(serial, r.error);
            return;
        }
        int w = 0, h = 0, dpi = 0;
        for (const QString &line : r.out.split('\n')) {
            const QString t = line.trimmed();
            // "Physical size: 1080x2400" / "Override size: 1080x2400"
            if (t.contains(QLatin1String("size")) && t.contains('x')) {
                const QString s2 = t.section(':', 1).trimmed();
                const QStringList wh = s2.split('x');
                if (wh.size() == 2) {
                    const int a = wh[0].toInt(), b = wh[1].toInt();
                    if (a > 0 && b > 0) { w = qMin(a, b); h = qMax(a, b); }
                }
            } else if (t.contains(QLatin1String("density"))) {
                const int d = t.section(':', 1).trimmed().toInt();
                if (d > 0) dpi = d;
            }
        }
        if (w > 0 && h > 0) m_nativeSize.insert(serial, QSize(w, h));
        if (dpi > 0) m_nativeDpi.insert(serial, dpi);
        qInfo().noquote() << QStringLiteral("设备原生屏 serial=%1 %2x%3 @%4dpi"
                                            "（仅诊断；默认档案是 %5x%6@%7，靠 ANDRODESK_DEFAULT_VD 覆盖）")
                                 .arg(serial).arg(w).arg(h).arg(dpi)
                                 .arg(kVdW).arg(kVdH).arg(kVdDpi);
    });
}

// 允许不用重编译就换默认档案：ANDRODESK_DEFAULT_VD="720x1280@120"
static bool envDefaultVd(int *w, int *h, int *dpi) {
    static bool parsed = false;
    static int dw = 0, dh = 0, dd = 0;
    if (!parsed) {
        parsed = true;
        const QString v = QString::fromLocal8Bit(qgetenv("ANDRODESK_DEFAULT_VD")).trimmed();
        if (!v.isEmpty()) {
            const QString wh = v.section('@', 0, 0);
            const QString d = v.section('@', 1, 1);
            const QStringList parts = wh.split('x');
            if (parts.size() == 2) {
                dw = parts[0].toInt();
                dh = parts[1].toInt();
                dd = d.toInt();
                qInfo().noquote() << QStringLiteral("默认档案来自环境变量 %1 → %2x%3@%4")
                                         .arg(v).arg(dw).arg(dh).arg(dd);
            }
        }
    }
    if (dw > 0 && dh > 0) {
        if (w) *w = dw;
        if (h) *h = dh;
        if (dpi) *dpi = dd > 0 ? dd : kVdDpi;
        return true;
    }
    return false;
}

QSize Shell::nativeSize(const QString &serial) const {
    int w = 0, h = 0, d = 0;
    if (envDefaultVd(&w, &h, &d)) return QSize(w, h);
    Q_UNUSED(serial);
    return QSize(kVdW, kVdH);      // 默认档案 = 固定值（用户指定）；机型差异只写日志
}

int Shell::nativeDpi(const QString &serial) const {
    int w = 0, h = 0, d = 0;
    if (envDefaultVd(&w, &h, &d)) return d;
    Q_UNUSED(serial);
    return kVdDpi;
}

int Shell::profileDpi(const QString &serial, const QString &pkg, int userId) const {
    QSettings st = profileStore();
    return st.value(QStringLiteral("profile/%1/%2@%3/dpi").arg(serial, pkg).arg(userId),
                    nativeDpi(serial)).toInt();
}

bool Shell::profileCover(const QString &serial, const QString &pkg, int userId) const {
    QSettings st = profileStore();
    return st.value(QStringLiteral("profile/%1/%2@%3/cover").arg(serial, pkg).arg(userId),
                    false).toBool();
}

bool Shell::profileKeyUhid(const QString &serial, const QString &pkg, int userId) const {
    QSettings st = profileStore();
    // 默认 = 注入。原因：在小米 HyperOS(A17) 上 uhid 键盘虽然建成了（内核能看到完整键值表、
    // dumpsys input 里也有 AssociatedDisplayUniqueIdByPort），但按键并没有真正进到 App ——
    // 注入方式（显式 setDisplayId）是稳的，所以默认走它，真想试真键盘在设置面板里单独开。
    return st.value(QStringLiteral("profile/%1/%2@%3/key").arg(serial, pkg).arg(userId), false)
        .toBool();
}

int Shell::profileMouse(const QString &serial, const QString &pkg, int userId) const {
    QSettings st = profileStore();
    const QVariant v = st.value(QStringLiteral("profile/%1/%2@%3/mouse").arg(serial, pkg).arg(userId), 0);
    // 旧值兼容：升级前这一项是 bool（true = 鼠标拍平档），现在要读成 1（注入鼠标）。
    // 不能直接 toInt()：ini 格式不保留类型，bool 会以字符串 "true"/"false" 读回来，
    // 对 "true" 调 toInt() 是 0 —— 老用户的鼠标档会被静默改成触摸。
    if (v.userType() == QMetaType::Bool) return v.toBool() ? 1 : 0;
    const QString s = v.toString().trimmed().toLower();
    if (s == QStringLiteral("true")) return 1;
    if (s == QStringLiteral("false")) return 0;
    return qBound(0, v.toInt(), 2);
}

int Shell::profileRight(const QString &serial, const QString &pkg, int userId) const {
    QSettings st = profileStore();
    return qBound(0, st.value(QStringLiteral("profile/%1/%2@%3/right").arg(serial, pkg).arg(userId),
                              0)
                         .toInt(),
                  1);
}

int Shell::profileQuality(const QString &serial, const QString &pkg, int userId) const {
    QSettings st = profileStore();
    return st.value(QStringLiteral("profile/%1/%2@%3/quality").arg(serial, pkg).arg(userId), 1)
        .toInt();
}

double Shell::profileZoom(const QString &serial, const QString &pkg, int userId) const {
    QSettings st = profileStore();
    return st.value(QStringLiteral("profile/%1/%2@%3/zoom").arg(serial, pkg).arg(userId), 0.0)
        .toDouble();
}

bool Shell::profileStrict(const QString &serial, const QString &pkg, int userId) const {
    QSettings st = profileStore();
    // 默认 false：老行为（拖窗口 = 改分辨率）。要固定就显式开。
    return st.value(QStringLiteral("profile/%1/%2@%3/strict").arg(serial, pkg).arg(userId),
                    false).toBool();
}

int Shell::profileW(const QString &serial, const QString &pkg, int userId) const {
    QSettings st = profileStore();
    return st.value(QStringLiteral("profile/%1/%2@%3/w").arg(serial, pkg).arg(userId),
                    nativeSize(serial).width()).toInt();
}

int Shell::profileOrient(const QString &serial, const QString &pkg, int userId) const {
    QSettings st = profileStore();
    // 缺省 -1 = “没存过”：调用方据此决定能否用帧尺寸推断（而不是默默当成竖屏）
    return st.value(QStringLiteral("profile/%1/%2@%3/orient").arg(serial, pkg).arg(userId), -1)
        .toInt();
}

int Shell::profileH(const QString &serial, const QString &pkg, int userId) const {
    QSettings st = profileStore();
    return st.value(QStringLiteral("profile/%1/%2@%3/h").arg(serial, pkg).arg(userId),
                    nativeSize(serial).height()).toInt();
}

// 唯一几何入口：VD = 内容槽位 ÷ 缩放（按 GuestWindow.h 里写死的那套定义反推）。
//   · 拖窗口（槽位变、缩放不变）→ 改虚拟屏分辨率 → 窗口越大看到越多内容，字不放大
//   · 改缩放（槽位不变）      → 也改虚拟屏分辨率，窗口尺寸不动
// 这样"调整窗口大小"和"调整缩放"是两个独立自由度，不会互相冒充。
// 偶数化：H.264 要求偶数；夹取：太小 App 布局会崩，太大超过编码器 4096 上限。
// 缩放比例（恢复**原始语义**）：缩放 = "1 个虚拟屏像素显示成多少屏幕像素"，
// 所以它改的是**窗口大小**，虚拟屏分辨率一个字都不动。
//   · 100% → 窗口内容 = 虚拟屏原生像素
//   · 50%  → 同一个窗口里塞下双倍内容（窗口变小一半）
// 装不下可用区就等比压回，日志写**实际生效值**（面板显示的也是实际值，不说谎）。
void Shell::applyZoomGeometry(GuestWindow *t, double pct, bool persist) {
    if (!t || !t->session()) return;
    const AppEntry &a = t->app();
    int vw = t->session()->frameWidth(t->winId());
    int vh = t->session()->frameHeight(t->winId());
    if (vw <= 0 || vh <= 0) {                       // 还没首帧：用档案里那块屏当基准
        vw = profileW(a.deviceSerial, a.pkg, a.userId);
        vh = profileH(a.deviceSerial, a.pkg, a.userId);
    }
    if (vw <= 0 || vh <= 0) return;

    // sizeWindowForZoom 内部会记下"实际生效"的百分比，并顺手屏蔽掉自己那次 resize
    // 触发的"改分辨率"回调（见 GuestWindow::m_skipGeomOnce）。
    t->sizeWindowForZoom(pct, vw, vh);

    if (persist) {
        const QString base = QStringLiteral("profile/%1/%2@%3").arg(a.deviceSerial, a.pkg)
                                 .arg(a.userId);
        // 只写缩放：分辨率没变，写 /w /h 会把“缩放”偷偷变成“改分辨率”（上一个版本的坑）
        ps::setValue(base + QStringLiteral("/zoom"), t->zoomPercent());
    }
    qInfo().noquote() << QStringLiteral("缩放 win=%1 请求 %2%% → 实际 %3%%（VD %4x%5 不变，窗口 %6x%7）")
                             .arg(t->winId()).arg(pct, 0, 'f', 0)
                             .arg(t->zoomPercent(), 0, 'f', 0)
                             .arg(vw).arg(vh).arg(t->width()).arg(t->height());
}

// 拖窗口 / 最大化：窗口尺寸变了，但**缩放比例不变** → 按 "VD = 内容槽位 ÷ 缩放" 换分辨率。
// （这是用户后来单独要求的"拖窗口改分辨率"，跟上面的缩放是两条独立的旋钮。）
void Shell::resizeVdToSlot(GuestWindow *t) {
    if (!t || !t->session()) return;
    const AppEntry &a = t->app();
    // ★ 锁定分辨率（从 MacDesk 移植）：VD 就是档案本身，拖窗口/最大化/全屏都不改它。
    //   窗口多大只决定宿主侧的显示缩放（可能黑边或裁切），屏内布局永远稳定。
    //   代价：全屏时不再能保证 1:1（这是锁定分辨率的应有之义，不是 bug）。
    if (t->strictRes()) {
        // 与 MacDesk 的 `recomputeTarget()` strict 分支完全对齐：那边是**每次都**
        // `requestGeometry(profile.w, profile.h, profile.dpi)`，即“每次几何重算都重新声明
        // VD 就是档案”。我们以前只在这种分支里打日志不动手，遇到别的路径
        // （dpi/预设/旋转）把 VD 改掉时就拉不回来。现在同样每回校一次（相同尺寸不重复下发）。
        const int pw = profileW(a.deviceSerial, a.pkg, a.userId);
        const int ph = profileH(a.deviceSerial, a.pkg, a.userId);
        const int pdpi = profileDpi(a.deviceSerial, a.pkg, a.userId);
        const int curW = t->session()->frameWidth(t->winId());
        const int curH = t->session()->frameHeight(t->winId());
        if (pw > 0 && ph > 0 && (curW != pw || curH != ph)) {
            t->session()->resizeWindow(t->winId(), pw, ph, pdpi);
            qInfo().noquote() << QStringLiteral(
                                     "几何 win=%1 锁定分辨率：VD 偏离档案 → 校回 %2x%3@%4")
                                     .arg(t->winId()).arg(pw).arg(ph).arg(pdpi);
        }
        const QSize cs0 = t->contentPixelSize();
        qInfo().noquote() << QStringLiteral(
                                 "几何 win=%1 锁定分辨率：VD 恒为档案 %2x%3@%4（槽位=%5x%6 只改显示缩放）")
                                 .arg(t->winId())
                                 .arg(pw)
                                 .arg(ph)
                                 .arg(pdpi)
                                 .arg(cs0.width())
                                 .arg(cs0.height());
        return;
    }
    const int dpi = profileDpi(a.deviceSerial, a.pkg, a.userId);
    const double z = qBound(0.25, t->zoomPercent() / 100.0, 4.0);

    const QSize cs = t->contentPixelSize();
    if (cs.width() < 80 || cs.height() < 80) return;

    int vw = qBound(128, int(std::lround(cs.width() / z)), 4096) & ~1;
    int vh = qBound(128, int(std::lround(cs.height() / z)), 4096) & ~1;
    // 显示被应用转成横屏时，宿主看到的「逻辑尺寸」是 VD buffer 的**转置**：
    // 逻辑 W = base H、逻辑 H = base W（平台把内容转 90° 塔进同一个 W×H buffer）。
    // 所以送去 resize 的 base 尺寸要换回来，否则竖着拖一下就被当成横屏尺寸，
    // 平台又会把 rotation 重置回 0 → 用户看到的横屏被拍回竖屏。
    if (t->rotation() & 1) std::swap(vw, vh);

    const int curW = t->session()->frameWidth(t->winId());
    const int curH = t->session()->frameHeight(t->winId());

    // 容差 2%（且至少 2px）：取整差/拖动抖动不该重建编码器
    const auto close = [](int x, int y) {
        return x > 0 && y > 0 && std::abs(x - y) <= std::max(2, int(x * 0.02));
    };
    if (close(vw, curW) && close(vh, curH)) {
        qInfo().noquote() << QStringLiteral("几何 win=%1 无需改分辨率 VD=%2x%3 zoom=%4%")
                                 .arg(t->winId()).arg(vw).arg(vh)
                                 .arg(t->zoomPercent(), 0, 'f', 0);
        return;
    }
    t->session()->resizeWindow(t->winId(), vw, vh, dpi);
    qInfo().noquote() << QStringLiteral("几何 win=%1 槽位=%2x%3 zoom=%4% → VD=%5x%6@%7")
                             .arg(t->winId()).arg(cs.width()).arg(cs.height())
                             .arg(t->zoomPercent(), 0, 'f', 0)
                             .arg(vw).arg(vh).arg(dpi);
}

// 锁定分辨率开关（从 MacDesk 的 VirtualAppDisplay.setStrictRes 移植）。
// 开 = 虚拟屏永远是档案里的 W×H×dpi；窗口只是视口（texGeom 负责黑边/裁切）。
// 关 = 回到老行为：拖窗口重算分辨率。
void Shell::applyStrictRes(GuestWindow *t, bool on) {
    if (!t || !t->session()) return;
    const AppEntry &a = t->app();
    t->setStrictRes(on);
    const QString base =
        QStringLiteral("profile/%1/%2@%3").arg(a.deviceSerial, a.pkg).arg(a.userId);
    // 走 ProfileStore（带跨进程锁）：直接 QSettings::setValue 是整文件读-改-写，
    // 窗口子进程同时在存几何时会把这一键覆盖掉 —— 那就是“设了、重启后也没了”的根因。
    ps::setValue(base + QStringLiteral("/strict"), on);

    if (!on) {
        qInfo().noquote() << QStringLiteral("锁定分辨率 → 关 win=%1（拖窗口恢复为改分辨率）")
                                 .arg(t->winId());
        // 与 MacDesk 对齐：那边 `setStrictRes(false)` 会 `flushNow()` → 重算几何，
        // 虚拟屏立即回到“跟随窗口”（VD = 槽位 ÷ 缩放）。这里以前只打日志直接 return，
        // 于是关掉锁定后 VD 还停在锁定值，得等用户再拖一下窗口才变 —— 行为不一致。
        resizeVdToSlot(t);
        return;
    }

    const int pw = profileW(a.deviceSerial, a.pkg, a.userId);
    const int ph = profileH(a.deviceSerial, a.pkg, a.userId);
    const int dpi = profileDpi(a.deviceSerial, a.pkg, a.userId);
    const int curW = t->session()->frameWidth(t->winId());
    const int curH = t->session()->frameHeight(t->winId());
    if (curW != pw || curH != ph) {
        // 立刻回到档案：否则会停在"最后一次拖动算出来的分辨率"，锁定就没有基准可言
        t->session()->resizeWindow(t->winId(), pw, ph, dpi);
    }
    // 窗口尺寸不动：它是用户自己定的，锁定分辨率只约束虚拟屏。
    qInfo().noquote() << QStringLiteral(
                             "锁定分辨率 → 开 win=%1 VD %2x%3 → %4x%5@%6（窗口 %7x%8 不变，只改显示缩放）")
                             .arg(t->winId()).arg(curW).arg(curH).arg(pw).arg(ph).arg(dpi)
                             .arg(t->width()).arg(t->height());
}

// 设置面板回填：档案里除了 dpi，还有画质、方向、锁定分辨率。以前只传 dpi，于是面板上
// 「画质」永远高亮「标准」、「方向」靠 fw>fh 猜、「锁定分辨率」靠窗口对象 —— 用户看到的
// 就是“这些设置没被记住”。现在全部以档案为准。
void Shell::bindPanel(GuestWindow *w) {
    if (!m_panel || !w) return;
    const AppEntry &a = w->app();
    m_panel->bind(w, profileDpi(a.deviceSerial, a.pkg, a.userId),
                  profileQuality(a.deviceSerial, a.pkg, a.userId),
                  profileOrient(a.deviceSerial, a.pkg, a.userId),
                  profileStrict(a.deviceSerial, a.pkg, a.userId));
}

// 一次把窗口当前的所有设置落盘（dpi/显示模式/输入方式/分辨率）
void Shell::saveProfile(const GuestWindow *w) {
    if (!w) return;
    const AppEntry &a = w->app();
    const QString base = QStringLiteral("profile/%1/%2@%3").arg(a.deviceSerial, a.pkg).arg(a.userId);
    int fw = nativeSize(a.deviceSerial).width(), fh = nativeSize(a.deviceSerial).height();
    if (w->session()) {
        const int cw = w->session()->frameWidth(w->winId());
        const int ch = w->session()->frameHeight(w->winId());
        if (cw > 0 && ch > 0) { fw = cw; fh = ch; }
    }
    // 一次锁内写完所有键（ProfileStore）：分开写就是十几次“整文件读-改-写”，
    // 窗口子进程的几何存档随时可能插进来把其中几个键覆盖掉。
    QHash<QString, QVariant> kv;
    kv.insert(base + QStringLiteral("/dpi"), profileDpi(a.deviceSerial, a.pkg, a.userId));
    kv.insert(base + QStringLiteral("/cover"), w->cover());
    kv.insert(base + QStringLiteral("/strict"), w->strictRes());
    kv.insert(base + QStringLiteral("/mouse"), int(w->mouseMode()));
    kv.insert(base + QStringLiteral("/key"), w->keyUhid());
    kv.insert(base + QStringLiteral("/right"), int(w->rightClick()));
    // 方向也落盘（1=横 0=竖）：以前只在切方向时写一次，拖窗口/改分辨率之后会被 /w /h
    // 的后续写入“漂”成与意图不一致；统一在存档时按当前帧尺寸重建一次。
    if (w->session()) {
        const int qfw = w->session()->frameWidth(w->winId());
        const int qfh = w->session()->frameHeight(w->winId());
        if (qfw > 0 && qfh > 0) kv.insert(base + QStringLiteral("/orient"), qfw > qfh ? 1 : 0);
    }
    // 锁定分辨率时不要把当前帧尺寸写回 /w /h：那时 VD 就是档案本身，
    // 而帧尺寸在 resize 过渡期可能还是旧值 —— 写回去等于把档案悄悄改了。
    if (!w->strictRes()) {
        kv.insert(base + QStringLiteral("/w"), fw);
        kv.insert(base + QStringLiteral("/h"), fh);
    }
    ps::setValues(kv);
    qInfo().noquote() << QStringLiteral("档案已保存 %1 %2x%3 cover=%4 strict=%5 mouse=%6 key=%7 right=%8")
                             .arg(base).arg(fw).arg(fh).arg(w->cover() ? 1 : 0)
                             .arg(w->strictRes() ? 1 : 0)
                             .arg(int(w->mouseMode()))
                             .arg(w->keyUhid() ? QStringLiteral("uhid") : QStringLiteral("inject"))
                             .arg(int(w->rightClick()));
}

void Shell::destroyWindow(GuestWindow *w) {
    if (!w) return;
    const QString key = winKey(w->app().deviceSerial, w->app().pkg, w->app().userId);
    m_windows.remove(key);
    if (m_panel && m_panel->target() == w) m_panel->closePanel("destroyed");
    w->hide();
    w->deleteLater();
    qInfo().noquote() << QStringLiteral("窗口销毁（停止 App，不再复用）key=%1").arg(key);
    // 窗口"销毁"（不是挂起）之后，这个窗口对象就永远回不来了，于是必须同时拆掉子进程：
    // 之前漏了这一步 —— 子进程留着、控制进程 m_procs 里仍是 Running，下次点同一个 App
    // 只会走"复用已开的子进程"并给它发 activate，而它 m_windows 已空（日志 cmd=activate win=-1），
    // 表现就是点了完全没反应（淘宝/企业微信/Clash 都这么"打不开"过，直到重启整个桌面）。
    if (m_role == Role::WindowProcess) {
        qInfo() << "窗口子进程：窗口已销毁（停止 App）→ 退出进程";
        QTimer::singleShot(0, qApp, &QCoreApplication::quit);
    } else {
        // 控制进程里走到这里（拔线兜底 / 将来若有内建窗口）：子进程同样要收掉，别留僵尸
        killChild(key, "window-destroyed");
    }
}

void Shell::openSettingsFor(GuestWindow *w) {
    if (!w) return;
    if (!m_panel) {
        m_panel = new SettingsPanel(this);
        connect(m_panel, &SettingsPanel::dpiChanged, this, [this](int dpi) {
            GuestWindow *t = m_panel->target();
            if (!t) return;
            if (t->session()) t->session()->setDpi(t->winId(), dpi);
            // dpi 也要写盘，所以直接给档案写一个 dpi 值再统一保存
            const AppEntry &a = t->app();
            ps::setValue(QStringLiteral("profile/%1/%2@%3/dpi").arg(a.deviceSerial, a.pkg)
                             .arg(a.userId),
                         dpi);
            saveProfile(t);
        });
        connect(m_panel, &SettingsPanel::coverChanged, this, [this](bool on) {
            GuestWindow *t = m_panel->target();
            if (!t) return;
            t->setCover(on);
            saveProfile(t);
        });
        connect(m_panel, &SettingsPanel::inputModeChanged, this, [this](int mode) {
            GuestWindow *t = m_panel->target();
            if (!t) return;
            t->setMouseMode(static_cast<MouseMode>(mode));   // 内部会下发 MMODE
            saveProfile(t);
        });
        connect(m_panel, &SettingsPanel::keyModeChanged, this, [this](bool uhid) {
            GuestWindow *t = m_panel->target();
            if (!t) return;
            t->setKeyUhid(uhid);       // 立刻下发 KMODE，不用重开窗口
            saveProfile(t);
        });
        connect(m_panel, &SettingsPanel::rightClickChanged, this, [this](int mode) {
            GuestWindow *t = m_panel->target();
            if (!t) return;
            t->setRightClick(static_cast<RightClick>(mode));   // 绑定在下次按下时生效
            saveProfile(t);
        });
        // 锁定分辨率（从 MacDesk 移植）：开就立刻把 VD 拉回档案，之后拖窗口不再改分辨率
        connect(m_panel, &SettingsPanel::strictResChanged, this, [this](bool on) {
            GuestWindow *t = m_panel->target();
            if (!t) return;
            applyStrictRes(t, on);
        });
        // 常见比例：高度沿用当前 VD（锁定分辨率下这就是档案高度），宽 = 高 × 比例（偶数化）
        connect(m_panel, &SettingsPanel::ratioPicked, this, [this](double ratio) {
            GuestWindow *t = m_panel->target();
            if (!t || !t->session() || ratio <= 0.0) return;
            const AppEntry &a = t->app();
            int h = t->session()->frameHeight(t->winId());
            if (h <= 0) h = profileH(a.deviceSerial, a.pkg, a.userId);
            int w = int(std::lround(h * ratio));
            w = qBound(128, w, 4096) & ~1;
            h = qBound(128, h, 4096) & ~1;
            const int dpi = profileDpi(a.deviceSerial, a.pkg, a.userId);
            t->session()->resizeWindow(t->winId(), w, h, dpi);
            // 窗口按新比例重算大小（保持同一缩放）：否则画面立刻缩成一条宽窄不一致的带
            t->sizeWindowForZoom(t->zoomPercent(), w, h);
            const QString base =
                QStringLiteral("profile/%1/%2@%3").arg(a.deviceSerial, a.pkg).arg(a.userId);
            QHash<QString, QVariant> kv;
            kv.insert(base + QStringLiteral("/w"), w);
            kv.insert(base + QStringLiteral("/h"), h);
            kv.insert(base + QStringLiteral("/orient"), w > h ? 1 : 0);
            ps::setValues(kv);
            qInfo().noquote() << QStringLiteral("比例 → %1：虚拟屏 %2x%3@%4（窗口 %5x%6）")
                                     .arg(ratio, 0, 'f', 3).arg(w).arg(h).arg(dpi)
                                     .arg(t->width()).arg(t->height());
        });
        connect(m_panel, &SettingsPanel::zoomChanged, this, [this](double pct) {
            GuestWindow *t = m_panel->target();
            if (!t) return;
            applyZoomGeometry(t, pct, /*persist=*/true);
        });
        connect(m_panel, &SettingsPanel::dpiStep, this, [this](int delta) {
            GuestWindow *t = m_panel->target();
            if (!t) return;
            const AppEntry &a = t->app();
            const int cur = profileDpi(a.deviceSerial, a.pkg, a.userId);
            const int next = qBound(72, cur + delta * 10, 640);
            if (next == cur) return;
            if (t->session()) t->session()->setDpi(t->winId(), next);
            ps::setValue(QStringLiteral("profile/%1/%2@%3/dpi").arg(a.deviceSerial, a.pkg)
                             .arg(a.userId), next);
            qInfo().noquote() << QStringLiteral("档案已保存 %1/%2@%3 dpi=%4（步进）")
                                     .arg(a.deviceSerial, a.pkg).arg(a.userId).arg(next);
        });
        connect(m_panel, &SettingsPanel::zoomStep, this, [this](int delta) {
            GuestWindow *t = m_panel->target();
            if (!t) return;
            // 以"实测值"为基准步进，避免被可用区夹过之后越点越偏
            const double cur = t->zoomPercent();
            const double next = qBound(25.0, (std::lround(cur / 5.0) + delta) * 5.0, 400.0);
            applyZoomGeometry(t, next, /*persist=*/true);
        });
        connect(m_panel, &SettingsPanel::qualityChanged, this, [this](int q) {
            GuestWindow *t = m_panel->target();
            if (!t) return;
            static const int kbps[3] = {4000, 10000, 20000};
            static const int fps[3] = {30, 60, 60};
            const int i = qBound(0, q, 2);
            if (t->session()) t->session()->setParams(t->winId(), kbps[i], fps[i]);
            const AppEntry &a = t->app();
            ps::setValue(QStringLiteral("profile/%1/%2@%3/quality").arg(a.deviceSerial, a.pkg)
                             .arg(a.userId), i);
            qInfo().noquote() << QStringLiteral("档案已保存 %1/%2@%3 quality=%4")
                                     .arg(a.deviceSerial, a.pkg).arg(a.userId).arg(i);
        });
        connect(m_panel, &SettingsPanel::orientationChanged, this, [this](int mode) {
            GuestWindow *t = m_panel->target();
            if (!t || !t->session()) return;
            const AppEntry &a = t->app();
            const QString base = QStringLiteral("profile/%1/%2@%3").arg(a.deviceSerial, a.pkg)
                                     .arg(a.userId);
            // 【照 MacDesk 抄】方向三档一律交给**平台**：
            //   -1 自动 = fixed-to-user-rotation default + user-rotation free
            //   0/1     = enabled + lock 0|1
            // 平台转屏后设备发 'R' 包 → 宿主旋纹理 + 交换窗口长宽（这套本来就有）。
            // 不再用“交换 VD 宽高”表达方向：两套机制叠加就是之前“画面歪/被压扁”的根源。
            t->session()->setRotationMode(t->winId(), mode);
            QHash<QString, QVariant> kv;
            kv.insert(base + QStringLiteral("/orient"), mode);
            ps::setValues(kv);
            qInfo().noquote() << QStringLiteral("方向 → %1（平台锁，VD 尺寸不动）win=%2")
                                     .arg(mode < 0 ? "自动（跟随 App）"
                                                   : (mode == 0 ? "竖屏" : "横屏"))
                                     .arg(t->winId());
        });
        connect(m_panel, &SettingsPanel::oneToOne, this, [this] {
            GuestWindow *t = m_panel->target();
            if (!t) return;
            // 1:1 = 虚拟屏分辨率 = 当前内容区像素，缩放 100%：看到的每一个像素都是原生的，不发虚
            // 1:1 = 缩放 100% → VD 正好等于内容区像素（窗口不动）
            applyZoomGeometry(t, 100.0, /*persist=*/true);
        });
        connect(m_panel, &SettingsPanel::resolutionChanged, this, [this](int w, int h, int presetDpi) {
            GuestWindow *t = m_panel->target();
            if (!t) return;
            const AppEntry &a = t->app();
            const QString base =
                QStringLiteral("profile/%1/%2@%3").arg(a.deviceSerial, a.pkg).arg(a.userId);
            // 预设里带的 dpi（0 = 保持当前）：MacDesk 的预设是 {w,h,dpi} 三元组，
            // 两者一起改才能得到"比例对、逻辑尺寸也对"的屏
            const bool dpiChanged = presetDpi > 0
                    && presetDpi != profileDpi(a.deviceSerial, a.pkg, a.userId);
            const int dpi = dpiChanged ? presetDpi : profileDpi(a.deviceSerial, a.pkg, a.userId);
            if (t->session()) t->session()->resizeWindow(t->winId(), w, h, dpi);
            // 原始语义：分辨率是**独立旋钮**，改它不许动缩放。所以窗口按"新 VD × 当前缩放"重算。
            const double z = t->zoomPercent();
            t->sizeWindowForZoom(z, w, h);
            QHash<QString, QVariant> kv;
            kv.insert(base + QStringLiteral("/w"), w);
            kv.insert(base + QStringLiteral("/h"), h);
            kv.insert(base + QStringLiteral("/orient"), w > h ? 1 : 0);
            kv.insert(base + QStringLiteral("/zoom"), z);
            if (dpiChanged) kv.insert(base + QStringLiteral("/dpi"), presetDpi);
            ps::setValues(kv);
            qInfo().noquote() << QStringLiteral("档案已保存 %1 %2x%3@%4（分辨率改变，缩放保持 %5%）")
                                     .arg(base).arg(w).arg(h).arg(dpi).arg(z, 0, 'f', 0);
        });
        connect(m_panel, &SettingsPanel::actionRequested, this, [this](int kind) {
            GuestWindow *t = m_panel->target();
            if (!t) return;
            switch (kind) {
            case SettingsPanel::ActFullscreen:
                t->toggleMaximize();
                break;
            case SettingsPanel::ActMinimize:
                t->minimizeWindow();
                m_panel->closePanel("minimized");
                break;
            case SettingsPanel::ActSuspend:
                t->suspendRemote();
                m_panel->closePanel("suspended");
                break;
            case SettingsPanel::ActRelaunch:
                // 重启 App：设备侧 am start 同一个组件（虚拟屏不动，所以 task 还在同一块屏上）
                if (t->session()) t->session()->relaunch(t->winId());
                m_panel->closePanel("relaunch");
                break;
            case SettingsPanel::ActStopApp:
                // 停止 App = 设备侧强制结束进程 + 释放虚拟屏 + 关掉窗口（不是挂起）。
                // 注意不能走 close()：closeEvent 的语义是"挂起"，而且 m_windows 里的条目
                // 必须一起删掉，否则下次点同一个 App 会 resume 到一个已经死掉的窗口。
                if (t->session()) t->session()->stopWindow(t->winId());
                destroyWindow(t);
                break;
            default:
                break;
            }
        });
        connect(m_panel, &SettingsPanel::closed, this, [] { });
    }
    const AppEntry &a = w->app();
    Q_UNUSED(a);
    bindPanel(w);
    m_panel->openNear(w->frameGeometry());
}

void Shell::toggleMenu(const char *why) {
    // 打一行来源：早期版本出现过"菜单自己开→关→开"的循环，日志里只有 close reason=toggle，
    // 完全看不出是谁在调。带上 why 才能一眼定位（托盘点击 / 窗口把手 / 热键 / 回归脚本）。
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (now - m_lastToggleMs < 1000) ++m_toggleBurst; else m_toggleBurst = 0;
    m_lastToggleMs = now;
    if (m_toggleBurst >= 6) {
        qWarning().noquote() << QStringLiteral("menu toggle 抖动 why=%1（1s 内第 %2 次）")
                                    .arg(QLatin1String(why)).arg(m_toggleBurst);
    }
    qInfo().noquote() << QStringLiteral("menu toggle why=%1").arg(QLatin1String(why));
    if (!m_menu->menuVisible()) refreshScreenState();   // 弹出前刷新屏幕开关的状态
    m_menu->toggle();
}

int Shell::windowCount() const {
    int n = 0;
    for (GuestWindow *w : m_windows) {
        if (w && w->isVisible()) ++n;
    }
    return n;
}

QStringList Shell::grabWindows(const QString &dir) const {
    QStringList saved;
    int i = 0;
    for (auto it = m_windows.constBegin(); it != m_windows.constEnd(); ++it) {
        GuestWindow *w = it.value();
        if (!w || !w->isVisible()) continue;
        const QString path = QStringLiteral("%1/androdesk_win%2.png").arg(dir).arg(i++);
        if (w->grab().save(path)) saved << path;
    }
    if (m_menu && m_menu->isVisible()) {
        const QString path = QStringLiteral("%1/androdesk_menu.png").arg(dir);
        if (m_menu->grab().save(path)) saved << path;
    }
    return saved;
}

} // namespace ad
