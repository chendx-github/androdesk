#include "CinnamonMenuProbe.h"

#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDebug>
#include <QRect>
#include <QTimer>

namespace ad {

// 在 Cinnamon 的 JS 运行时里找到主菜单 applet（uuid 固定是 menu@cinnamon.org），
// 直接读它的 popup 状态与 actor 几何。返回 "开/关,x,y,w,h"，找不到就返回空串。
// 用一段自执行函数而不是一条语句，避免 Eval 的表达式语义在旧版本上不兼容。
static const char *kScript =
    "(function(){"
    "var f=null;"
    "Main.panelManager.panels.forEach(function(p){"
    "[p._leftBox,p._centerBox,p._rightBox].forEach(function(b){"
    "b.get_children().forEach(function(c){"
    "if(c._applet&&c._applet._uuid===\"menu@cinnamon.org\")f=c._applet;});});});"
    "if(!f)return \"\";"
    "var m=f.menu;if(!m)return \"\";"
    "var o=!!m.isOpen;"
    "var a=m.actor;var p2=a.get_transformed_position();var s=a.get_size();"
    "return (o?\"1\":\"0\")+\",\"+Math.round(p2[0])+\",\"+Math.round(p2[1])+\",\""
    "+Math.round(s[0])+\",\"+Math.round(s[1]);"
    "})()";

CinnamonMenuProbe::CinnamonMenuProbe(QObject *parent) : QObject(parent) {}

void CinnamonMenuProbe::start(int intervalMs) {
    if (!QDBusConnection::sessionBus().isConnected()) {
        qWarning() << "Cinnamon 菜单探针：session bus 不可用";
        return;
    }
    m_timer = new QTimer(this);
    m_timer->setInterval(intervalMs);
    connect(m_timer, &QTimer::timeout, this, &CinnamonMenuProbe::query);
    m_timer->start();
    query();      // 别等第一个 tick：可用性要尽早知道
}

void CinnamonMenuProbe::stop() {
    if (m_timer) m_timer->stop();
}

void CinnamonMenuProbe::query() {
    if (m_inFlight) return;      // 上一问还没回来就别堆请求
    auto *iface = QDBusConnection::sessionBus().interface();
    if (!iface || !iface->isServiceRegistered(QStringLiteral("org.Cinnamon"))) return;
    QDBusMessage msg = QDBusMessage::createMethodCall(
        QStringLiteral("org.Cinnamon"), QStringLiteral("/org/Cinnamon"),
        QStringLiteral("org.Cinnamon"), QStringLiteral("Eval"));
    msg << QString::fromUtf8(kScript);
    m_inFlight = true;
    auto *watcher = new QDBusPendingCallWatcher(
        QDBusConnection::sessionBus().asyncCall(msg, 900), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this,
            [this](QDBusPendingCallWatcher *w) {
                QDBusPendingReply<bool, QString> reply = *w;
                w->deleteLater();
                m_inFlight = false;
                if (reply.isError()) {
                    if (!m_everReplied)
                        qWarning().noquote() << "Cinnamon 菜单探针：Eval 失败"
                                             << reply.error().message();
                    return;
                }
                onReply(reply.argumentAt<0>(), reply.argumentAt<1>());
            });
}

void CinnamonMenuProbe::onReply(bool ok, const QString &result) {
    if (!ok) return;
    QString r = result.trimmed();
    // Cinnamon 的 Eval 会把 JS 结果 JSON.stringify 一遍 → 字符串带引号
    if (r.size() >= 2 && r.startsWith(QLatin1Char('"')) && r.endsWith(QLatin1Char('"')))
        r = r.mid(1, r.size() - 2);
    const QStringList f = r.split(QLatin1Char(','));
    if (f.size() != 5) return;                 // 找不到 applet / 脚本不适用
    bool okN = false;
    const int x = f[1].toInt(&okN);
    if (!okN) return;
    const int y = f[2].toInt(), w = f[3].toInt(), h = f[4].toInt();
    if (w <= 0 || h <= 0) return;

    const bool first = !m_everReplied;
    m_everReplied = true;
    if (!m_available) {
        m_available = true;
        qInfo().noquote() << QStringLiteral("Cinnamon 菜单探针可用（menu@cinnamon.org 已定位，"
                                            "几何 %1x%2@%3,%4）")
                                 .arg(w).arg(h).arg(x).arg(y);
    }
    m_rect = QRect(x, y, w, h);
    const bool nowOpen = f[0] == QLatin1String("1");
    if (first) {
        m_open = nowOpen;
        if (nowOpen) emit opened(m_rect);
        return;
    }
    if (nowOpen == m_open) return;
    m_open = nowOpen;
    qInfo().noquote() << QStringLiteral("Cinnamon 菜单%1 %2x%3@%4,%5")
                             .arg(nowOpen ? QStringLiteral("打开") : QStringLiteral("关闭"))
                             .arg(w).arg(h).arg(x).arg(y);
    if (nowOpen) emit opened(m_rect);
    else emit closed();
}

} // namespace ad