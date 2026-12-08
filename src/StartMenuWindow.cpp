#include "StartMenuWindow.h"

#include "GuestWindow.h"

#include <QGuiApplication>
#include <QInputMethod>
#include <QInputMethodEvent>

#include <QApplication>
#include <QFocusEvent>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QScreen>
#include <QCursor>
#include <QDateTime>
#include <QGuiApplication>
#include <QTimer>

namespace ad {

// 一次交互之后还要"保住"菜单多久：够用户看完滚动结果、再决定点哪个
static constexpr qint64 kHoldAfterInputMs = 2200;

static constexpr double kPanelW = 350.0;
static constexpr double kPanelH = 430.0;
static constexpr double kRadius = 10.0;
static constexpr double kShadow = 10.0;

StartMenuWindow::StartMenuWindow(QObject *parent) : QWidget(nullptr) {
    Q_UNUSED(parent);
    const QByteArray sc = qgetenv("ANDRODESK_UI_SCALE");
    if (!sc.isEmpty()) {
        bool ok = false;
        const double v = sc.toDouble(&ok);
        if (ok && v > 0.2) m_ui.setScale(v);
    }
    // 独立顶层窗口：无边框 + 透明（自己画圆角与阴影边距）
    setWindowFlags(Qt::Tool | Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint);
    setAttribute(Qt::WA_TranslucentBackground, true);
    setAttribute(Qt::WA_ShowWithoutActivating, false);
    setFocusPolicy(Qt::StrongFocus);
    // 自定义绘制的搜索框：不开这个属性的话输入法根本不会把事件投过来
    setAttribute(Qt::WA_InputMethodEnabled, true);
    setWindowTitle(QStringLiteral("androdesk 开始菜单"));
    m_view.setFillSurface(true);

    const double margin = m_ui.dp(kShadow);
    resize(int(m_ui.dp(kPanelW) + margin * 2), int(m_ui.dp(kPanelH) + margin * 2));
    qInfo().noquote() << QStringLiteral("menu 面板尺寸 %1×%2 dp（缩放 %3）")
                             .arg(kPanelW).arg(kPanelH).arg(m_ui.scale());

    m_caretTimer = new QTimer(this);
    m_caretTimer->setInterval(100);
    connect(m_caretTimer, &QTimer::timeout, this, [this] {
        m_caret += 1;
        m_view.tickCaret(m_caret);
        if (isVisible()) update();
    });
    m_caretTimer->start();
}

void StartMenuWindow::setTabIndex(int index) {
    if (index < 0 || index == m_view.tab) return;
    m_view.tab = index;
    update();
}

void StartMenuWindow::setDevices(const QStringList &names) {
    m_view.setDevices(names);
    rebuild();
}

// 设备屏幕状态：由 Shell 轮询/回读后推进来（菜单自己不碰 adb）。
void StartMenuWindow::setScreenState(bool known, bool on) {
    if (m_view.screenKnown() == known && m_view.screenOn() == on) return;
    m_view.setScreenState(known, on);
    qInfo().noquote() << QStringLiteral("menu 屏幕状态 known=%1 on=%2")
                             .arg(known).arg(on);
    update();
}

void StartMenuWindow::setEntries(const QList<CatalogEntry> *entries) {
    m_view.setAll(entries);
    rebuild();
    // 应用目录可能比菜单晚到（开机时系统菜单恰好开着 → 跟随逻辑先弹了空菜单），
    // 就地刷新后打一行，便于确认"不是空菜单"。
    if (isVisible())
        qInfo().noquote() << QStringLiteral("menu entries 更新 n=%1（菜单已显示，就地刷新）")
                                 .arg(m_view.rowCount());
}

// 查询串变了：重置滚动/高亮、重算匹配、打日志。键盘、输入法、粘贴都走这里，
// 避免几处各写一遍把 hover/scroll 状态搞乱（早先就出现过 scroll 不归零看着像"搜不到"）。
void StartMenuWindow::afterQueryChanged(const char *why) {
    m_view.scroll = 0;
    m_view.preedit.clear();
    m_view.refresh(m_ui);
    m_view.hover = m_view.rowCount() > 0 ? 0 : -1;
    qInfo().noquote() << QStringLiteral("menu query=%1 matched=%2 cols=%3 via=%4")
                             .arg(m_view.query).arg(m_view.rowCount())
                             .arg(m_view.columns()).arg(QLatin1String(why));
    update();
}

void StartMenuWindow::rebuild() {
    m_view.layout(QSizeF(size()), m_ui);
    m_view.refresh(m_ui);
    update();
}

QPoint StartMenuWindow::defaultAnchor() const {
    // 屏幕左下角（系统面板之上）—— 拿到 Cinnamon 菜单矩形后换成"贴它右侧"
    QScreen *s = QGuiApplication::primaryScreen();
    const QRect a = s ? s->availableGeometry() : QRect(0, 0, 1920, 1080);
    return QPoint(a.left() + 8, a.bottom() - height() + int(m_ui.dp(kShadow)));
}

void StartMenuWindow::openAt(const QPoint &globalBottomLeft, bool takeFocus) {
    // 小屏/被面板挤过的可用区：先把面板收进可用高度，再定位（否则底边会被推出屏幕）
    QScreen *scr = QGuiApplication::primaryScreen();
    const QRect avail = scr ? scr->availableGeometry() : rect().adjusted(0, 0, 1920, 1080);
    const int maxH = avail.height() - 12;
    if (height() > maxH) {
        resize(width(), maxH);
        qInfo().noquote() << QStringLiteral("menu 高度收缩到可用区 %1").arg(maxH);
    }
    m_view.query.clear();
    m_view.preedit.clear();
    m_view.scroll = 0;
    m_view.open = true;
    rebuild();
    move(globalBottomLeft.isNull() ? defaultAnchor() : globalBottomLeft);
    // 跟随模式（takeFocus=false）**绝对不能抢焦点**：一抢就会把系统菜单关掉，
    // "跟随"就变成了"抢"。WA_ShowWithoutActivating 比 show() 后再避让可靠。
    m_followMode = !takeFocus;
    m_userEngaged = false;
    // 关键：窗口可能已经开着（开机自弹的菜单、上一次跟随）。已映射的窗口再 show() 不会重新应用
    // WA_ShowWithoutActivating，它依旧持有焦点 → 表现成「我们的菜单抢走了键盘」。所以先 hide。
    if (isVisible()) hide();
    setAttribute(Qt::WA_ShowWithoutActivating, m_followMode);
    show();
    raise();
    if (takeFocus) {
        activateWindow();
        setFocus();
    }
    qInfo().noquote() << QStringLiteral("menu window open pos=%1,%2 apps=%3 focus=%4 active=%5 follow=%6")
                             .arg(x()).arg(y()).arg(m_view.rowCount()).arg(takeFocus)
                             .arg(isActiveWindow()).arg(m_followMode);
}

void StartMenuWindow::toggle() {
    if (isVisible()) {
        closeMenu("toggle");
    } else {
        openAt(QPoint());
    }
}

// 鼠标"在附近"的判据：菜单外扩 N 像素。要盖住"从系统菜单滑到我们菜单"的那段空隙，
// 否则鼠标刚离开系统菜单、还没进我们菜单的那一瞬会被判成"人走了"。
void StartMenuWindow::noteInput() { m_lastInputMs = QDateTime::currentMSecsSinceEpoch(); }

bool StartMenuWindow::holdsOpen() const {
    if (!isVisible()) return false;
    // ① 鼠标压在菜单上或贴着它（含两者之间那段空隙）
    const QPoint g = QCursor::pos();
    const int pad = int(m_ui.dp(28));
    if (frameGeometry().adjusted(-pad, -pad, pad, pad).contains(g)) return true;
    // ② 刚操作过（点/滚轮/打字），给一点余量让"操作完成"
    if (m_lastInputMs > 0
        && QDateTime::currentMSecsSinceEpoch() - m_lastInputMs < kHoldAfterInputMs) {
        return true;
    }
    // ③ 正在拖/按住不放
    if (QGuiApplication::mouseButtons() != Qt::NoButton) return true;
    return false;
}

// 跟随模式下的"吞点击"补偿。
// 系统菜单开着时它有全局 grab：落在我们菜单上的第一次点击会被它吃掉（只用来关它自己）。
// 于是用户看到的现象是"点了没反应"。这里的做法是：系统菜单一关、鼠标正在我们菜单上，
// 而我们在最近 250ms 内**没有**收到过真正的按下 → 把这次点击按同一个坐标补放一次。
bool StartMenuWindow::replayClickIfMissed(const QPoint &globalPos) {
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (now - m_lastPressMs < 250) return false;          // 真的送到了，别重复触发
    const QPoint local = mapFromGlobal(globalPos);
    if (!rect().contains(local)) return false;
    qInfo().noquote() << QStringLiteral("跟随：补放一次被系统菜单吞掉的点击 at %1,%2")
                             .arg(globalPos.x()).arg(globalPos.y());
    handlePressAt(QPointF(local));
    return true;
}

void StartMenuWindow::scrollBySteps(double steps) {
    if (m_view.wheelSteps(steps)) {
        noteInput();
        qInfo().noquote() << QStringLiteral("menu scroll=%1（跟随态由 raw 滚轮驱动）")
                                 .arg(m_view.scroll);
        update();
    }
}

void StartMenuWindow::closeMenu(const char *reason) {
    if (!isVisible()) return;
    hide();
    m_followMode = false;      // 下次弹出（托盘/把手/快捷键）恢复“正常焦点 + 失焦收起”语义
    m_userEngaged = false;
    setAttribute(Qt::WA_ShowWithoutActivating, false);
    qInfo().noquote() << QStringLiteral("menu window close reason=%1").arg(reason);
}

void StartMenuWindow::launchRow(int row) {
    const CatalogEntry *ce = m_view.rowEntry(row);
    if (!ce) {
        qWarning() << "menu launch: 这一行没有应用";
        return;
    }
    AppEntry a = ce->app;
    const int tab = m_view.tab;
    a.deviceSerial.clear();      // 由 Shell 按当前标签页填
    qInfo().noquote() << QStringLiteral("menu launch row=%1 pkg=%2 act=%3 user=%4 tab=%5")
                             .arg(row).arg(a.pkg, a.activity).arg(a.userId).arg(tab);
    emit deviceChosen(tab);
    emit launchRequested(a);
}

void StartMenuWindow::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    // 窗口 = 面板 + 透明阴影边距：把 view 的坐标系平移过去
    m_view.layoutIn(QRectF(QPointF(m_ui.dp(kShadow), m_ui.dp(kShadow)),
                           QSizeF(m_ui.dp(kPanelW), m_ui.dp(kPanelH))), m_ui);
    m_view.draw(p, m_ui);
}

void StartMenuWindow::mousePressEvent(QMouseEvent *e) {
    m_lastPressMs = QDateTime::currentMSecsSinceEpoch();
    handlePressAt(e->position());
}

// 按下处理抽出来，是因为跟随模式下还有一条"补一次点击"的路径（见 replayClickIf未送达）。
void StartMenuWindow::handlePressAt(const QPointF &local) {
    m_userEngaged = true;
    noteInput();      // 用户真的在操作我们（跟随模式下决定「系统菜单关了要不要收我们」）
    const auto hit = m_view.hitTest(local);
    using K = StartMenu::Kind;
    switch (hit.kind) {
    case K::Row:
        m_view.hover = hit.index;
        launchRow(hit.index);
        return;
    case K::Tab:
        m_view.tab = hit.index;
        rebuild();
        emit deviceChosen(hit.index);
        update();
        return;
    case K::Agent:
        qInfo().noquote() << QStringLiteral("menu 受控端：请求重新下发");
        emit agentStartRequested();
        update();
        return;
    case K::Refresh:
        qInfo().noquote() << QStringLiteral("menu 刷新：手动重读设备/应用/屏态");
        emit refreshRequested();
        update();
        return;
    case K::Screen: {
        // 只上报“想变成什么”，真正发命令由 Shell 做（菜单不管设备连接）。
        // 安全兜底：状态未知时一律请求**点亮**。因为状态读不到时若还按显示值去“灭”，
        // 用户就再也点不回来（实测：屏已灭、状态没更新 → 每次点击都在重复灭屏）。
        const bool wantOff = m_view.screenKnown() && m_view.screenOn();
        qInfo().noquote() << QStringLiteral("menu 屏幕开关：当前=%1 → 请求=%2")
                                 .arg(m_view.screenKnown() ? (m_view.screenOn() ? "on" : "off")
                                                           : "unknown")
                                 .arg(wantOff ? "off" : "on");
        emit screenToggleRequested(wantOff);
        update();
        return;
    }
    case K::Search: {
        // 搜索框：必须真的把键盘焦点抢过来，否则用户看到的就是"点了没反应、打不进字"。
        // 跟随模式下窗口是 WA_ShowWithoutActivating 起来的（不抢焦点才不会把系统菜单关掉），
        // 那种状态下 setFocus() 只是窗口内部焦点，按键仍然发给别的程序。
        // 用户已经明确点在输入框上 → 此时抢焦点是用户意图，允许把系统菜单关掉。
        qInfo().noquote() << QStringLiteral("menu 点击搜索框 → 进入输入态 follow=%1 active=%2")
                                 .arg(m_followMode).arg(isActiveWindow());
        m_followMode = false;
        setAttribute(Qt::WA_ShowWithoutActivating, false);
        raise();
        activateWindow();
        setFocus(Qt::MouseFocusReason);
        m_view.focused = true;
        noteInput();
        // 候选窗要贴到搜索框：显式 update + show，部分输入法不会自己弹
        QGuiApplication::inputMethod()->update(Qt::ImQueryInput);
        QGuiApplication::inputMethod()->show();
        update();
        return;
    }
    case K::Dismiss:
    case K::Close:
        closeMenu("click");
        return;
    case K::None:
    default:
        setFocus();
        return;
    }
}

void StartMenuWindow::mouseMoveEvent(QMouseEvent *e) {
    noteInput();
    const auto hit = m_view.hitTest(e->position());
    const int hover = hit.kind == StartMenu::Kind::Row ? hit.index : -1;
    // 图标化之后，按钮含义靠页脚说明补回来 → 悬停的图标也要记下来
    const auto chip = (hit.kind == StartMenu::Kind::None || hit.kind == StartMenu::Kind::Dismiss
                       || hit.kind == StartMenu::Kind::Row)
                          ? StartMenu::Kind::None
                          : hit.kind;
    if (hover != m_view.hover || chip != m_view.hoverChip()) {
        m_view.hover = hover;
        m_view.setHoverChip(chip);
        update();
    }
}

void StartMenuWindow::wheelEvent(QWheelEvent *e) {
    noteInput();
    // 和 guest 窗口共用同一个方向开关，避免"菜单和 App 里手感相反"这种更难受的情况
    const double sign = wheel::natural() ? -1.0 : 1.0;
    if (m_view.wheelSteps(sign * e->angleDelta().y() / 120.0)) {
        update();
        e->accept();
        return;
    }
    QWidget::wheelEvent(e);
}

// ------------------------------------------------------------------ 输入法
// 自定义绘制的搜索框默认收不到输入法：必须 WA_InputMethodEnabled + 实现
// inputMethodEvent()，并回答 inputMethodQuery 的光标矩形（否则候选窗会飘到屏幕左上角）。
void StartMenuWindow::inputMethodEvent(QInputMethodEvent *e) {
    noteInput();
    m_userEngaged = true;
    const QString commit = e->commitString();
    const QString pre = e->preeditString();
    if (e->replacementStart() != 0 || e->replacementLength() != 0) {
        // 输入法要求替换已有片段（例如选词后回改）
        const int start = qMax(0, int(m_view.query.size()) + e->replacementStart());
        const int len = qMax(0, e->replacementLength());
        m_view.query.remove(start, len);
        m_view.query.insert(start, commit);
    } else if (!commit.isEmpty()) {
        m_view.query += commit;
    }
    m_view.preedit = pre;
    if (!commit.isEmpty() || pre.isEmpty()) {
        afterQueryChanged(commit.isEmpty() ? "ime-empty" : "ime-commit");
    } else {
        update();          // 只有组字变化：刷新显示即可
    }
    qInfo().noquote() << QStringLiteral("menu ime commit=%1 preedit=%2 query=%3")
                             .arg(commit, pre, m_view.query);
    e->accept();
}

QVariant StartMenuWindow::inputMethodQuery(Qt::InputMethodQuery q) const {
    switch (q) {
    case Qt::ImEnabled:
        return true;
    case Qt::ImHints:
        return int(Qt::ImhNoPredictiveText | Qt::ImhNoAutoUppercase);
    case Qt::ImCursorRectangle:
        // 光标矩形给到搜索框内部（输入法候选窗会贴在它下面）
        return m_view.panelRect().isEmpty()
                   ? QRectF(0, 0, 1, 1)
                   : QRectF(m_view.searchRect());
    case Qt::ImCursorPosition:
        return int(m_view.query.size());
    case Qt::ImSurroundingText:
        return m_view.query;
    case Qt::ImCurrentSelection:
        return QString();
    case Qt::ImAnchorPosition:
        return int(m_view.query.size());
    default:
        return QWidget::inputMethodQuery(q);
    }
}

void StartMenuWindow::debugImeInput(const QString &text) {
    // 先来一段 preedit（模拟拼音组字中），再提交中文（模拟空格选词）
    if (text.contains(QLatin1Char('|'))) {
        const QStringList parts = text.split(QLatin1Char('|'));
        // Qt6 里 preedit 只能通过构造函数给（没有 setPreeditString）
        QInputMethodEvent pre(parts.value(0), {});
        inputMethodEvent(&pre);
        QInputMethodEvent commit;
        commit.setCommitString(parts.value(1));
        inputMethodEvent(&commit);
    } else {
        QInputMethodEvent commit;
        commit.setCommitString(text);
        inputMethodEvent(&commit);
    }
    qInfo().noquote() << QStringLiteral("冒烟：合成输入法事件 %1 → query=%2 matched=%3")
                             .arg(text, m_view.query).arg(m_view.rowCount());
}

void StartMenuWindow::showEvent(QShowEvent *e) {
    QWidget::showEvent(e);
    // 让输入法知道"这里现在可以输入"，并把候选窗定位到搜索框
    QGuiApplication::inputMethod()->update(Qt::ImQueryInput);
    qInfo().noquote() << QStringLiteral("menu show：QT_IM_MODULE=%1 platform=%2 输入法已启用=%3")
                             .arg(QString::fromLocal8Bit(qgetenv("QT_IM_MODULE")),
                                  QGuiApplication::platformName())
                             .arg(testAttribute(Qt::WA_InputMethodEnabled) ? 1 : 0);
}

void StartMenuWindow::keyPressEvent(QKeyEvent *e) {
    m_userEngaged = true;
    noteInput();
    switch (e->key()) {
    case Qt::Key_Escape:
        closeMenu("esc");
        return;
    case Qt::Key_Return:
    case Qt::Key_Enter:
        launchRow(m_view.hover >= 0 ? m_view.hover : 0);
        return;
    // 网格导航：上下 = 跳一整行（±列数），左右 = 同一行内移一格，PageUp/Down = 翻一屏
    case Qt::Key_Down:
        m_view.moveHover(qMax(1, m_view.columns()), m_ui);
        update();
        return;
    case Qt::Key_Up:
        m_view.moveHover(-qMax(1, m_view.columns()), m_ui);
        update();
        return;
    case Qt::Key_Right:
        m_view.moveHover(1, m_ui);
        update();
        return;
    case Qt::Key_Left:
        m_view.moveHover(-1, m_ui);
        update();
        return;
    case Qt::Key_PageDown:
        m_view.moveHover(qMax(1, m_view.columns()) * qMax(1, m_view.visibleRows()), m_ui);
        update();
        return;
    case Qt::Key_PageUp:
        m_view.moveHover(-qMax(1, m_view.columns()) * qMax(1, m_view.visibleRows()), m_ui);
        update();
        return;
    case Qt::Key_Backspace:
        if (!m_view.preedit.isEmpty()) {
            QWidget::keyPressEvent(e);
            return;
        }
        m_view.query.chop(1);
        afterQueryChanged("backspace");
        return;
    default:
        break;
    }
    // 输入法组字期间，按键归输入法（否则会把拼音字母当查询串追加进去）
    if (!m_view.preedit.isEmpty()) {
        QWidget::keyPressEvent(e);
        return;
    }
    if (!e->text().isEmpty() && e->text().at(0).isPrint()
        && !(e->modifiers() & Qt::ControlModifier)) {
        m_view.query += e->text();
        afterQueryChanged("typed");
        return;
    }
    QWidget::keyPressEvent(e);
}

void StartMenuWindow::focusInEvent(QFocusEvent *e) {
    QWidget::focusInEvent(e);
    // 视图只知道"亮边框 + 画光标"这一件事；键盘事件由本窗口的 keyPressEvent 收
    if (!m_view.focused) {
        m_view.focused = true;
        update();
    }
}

void StartMenuWindow::focusOutEvent(QFocusEvent *e) {
    if (m_view.focused) {
        m_view.focused = false;
        update();
    }
    // 跟随模式：焦点本来就在系统菜单/guest 那边，失焦不是"用户点走了"，不收起。
    // （早期没这条时，map 后一次瞬时焦点再被系统菜单抢回去就会把自己关掉：
    //  实测日志 `menu window open … focus=0` 紧跟 `menu window close reason=focusout`。）
    if (m_followMode) {
        QWidget::focusOutEvent(e);
        return;
    }
    // 失焦即隐藏（点桌面、切到别的窗口都会关）；延时 80ms 是为了让"点行 → 启动"
    // 的那次点击先被处理掉，否则会出现"菜单先关、点击丢失"。
    QTimer::singleShot(80, this, [this] {
        if (!underMouse() && !hasFocus()) closeMenu("focusout");
    });
    QWidget::focusOutEvent(e);
}

} // namespace ad
