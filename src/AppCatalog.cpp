#include "AppCatalog.h"

#include <QCryptographicHash>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QStandardPaths>

namespace ad {

AppCatalog::AppCatalog(QObject *parent) : QObject(parent) {}

void AppCatalog::attach(DeviceSession *session) {
    if (!session || m_session == session) return;
    m_session = session;
    m_serial = session->info().serial;
    m_loading = true;

    connect(session, &DeviceSession::usersLoaded, this,
            [this](const QString &serial, const QList<int> &users) {
                if (serial != m_serial) return;
                QStringList us;
                for (int u : users) us << QString::number(u);
                qInfo().noquote() << QStringLiteral("users=[%1] serial=%2")
                                         .arg(us.join(','), m_serial);
                for (int u : users) m_session->requestApps(u);
            });
    connect(session, &DeviceSession::appsLoaded, this, &AppCatalog::onAppsLoaded);
    connect(session, &DeviceSession::iconLoaded, this, &AppCatalog::onIconLoaded);

    m_session->requestUsers();
}

QString AppCatalog::cachePath(const QString &pkg, int userId) const {
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::CacheLocation)
                        + QStringLiteral("/androdesk/%1").arg(m_serial);
    QDir().mkpath(dir);
    return dir + QStringLiteral("/%1@%2.png").arg(pkg).arg(userId);
}

void AppCatalog::onAppsLoaded(const QString &serial, int userId, const QList<AppEntry> &apps) {
    if (serial != m_serial) return;
    if (apps.isEmpty()) return;
    m_byUser.insert(QString::number(userId), apps);

    for (const AppEntry &a : apps) {
        const QString k = a.key();
        if (m_index.contains(k)) continue;
        CatalogEntry ce;
        ce.app = a;
        // 先读磁盘缓存，没有的稍后统一请求（第二次启动就零流量了）
        QFile f(cachePath(a.pkg, a.userId));
        if (f.open(QIODevice::ReadOnly)) {
            QPixmap pm;
            if (pm.loadFromData(f.readAll())) ce.icon = QIcon(pm);
        }
        m_index.insert(k, m_entries.size());
        m_entries.push_back(ce);
    }
    requestMissingIcons();
    emit updated();
}

void AppCatalog::requestMissingIcons() {
    if (!m_session) return;
    int requested = 0;
    for (const CatalogEntry &ce : m_entries) {
        if (ce.icon.isNull() && !m_iconRequested.value(ce.app.key(), false)) {
            m_iconRequested[ce.app.key()] = true;
            m_session->requestIcon(ce.app.pkg);
            if (++requested >= 12) break;      // 每次最多要 12 个，避免瞬时刷屏
        }
    }
}

void AppCatalog::onIconLoaded(const QString &pkg, const QByteArray &png) {
    bool any = false;
    for (CatalogEntry &ce : m_entries) {
        if (ce.app.pkg != pkg || !ce.icon.isNull()) continue;
        if (png.isEmpty()) continue;
        QPixmap pm;
        if (!pm.loadFromData(png)) continue;
        ce.icon = QIcon(pm);
        QFile f(cachePath(pkg, ce.app.userId));
        if (f.open(QIODevice::WriteOnly)) f.write(png);
        any = true;
    }
    if (any) {
        requestMissingIcons();
        emit updated();
    }
}

QList<CatalogEntry> AppCatalog::filter(const QString &text) const {
    if (text.trimmed().isEmpty()) return m_entries;
    const QString q = text.trimmed().toLower();
    QList<CatalogEntry> out;
    for (const CatalogEntry &ce : m_entries) {
        if (ce.app.label.toLower().contains(q) || ce.app.pkg.toLower().contains(q)
            || ce.app.activity.toLower().contains(q)) {
            out.push_back(ce);
        }
    }
    return out;
}

const CatalogEntry *AppCatalog::find(const QString &pkg, int userId) const {
    const int i = m_index.value(QStringLiteral("%1@%2").arg(pkg).arg(userId), -1);
    if (i < 0 || i >= m_entries.size()) return nullptr;
    return &m_entries.at(i);
}

} // namespace ad