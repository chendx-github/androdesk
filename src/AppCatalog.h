// AppCatalog —— 设备上的可启动 App 清单 + 图标缓存（MacDesk 的 AppCatalog/AppSearch 桌面版）。
//
// 为什么图标要从设备端拿而不是 PC 端解析 APK：
//   设备端以 shell 身份有完整 PackageManager，一条 ICON 命令就返回 PNG（实测 28ms/个）；
//   PC 端要 `pm path` → 拉 APK（几十 MB）→ 解压找 drawable → 还要处理 vector XML。
// 缓存：~/.cache/androdesk/<serial>/<pkg>.png，第二次启动零流量。
#pragma once

#include "AppTypes.h"
#include "DeviceSession.h"

#include <QHash>
#include <QIcon>
#include <QList>
#include <QPixmap>
#include <QObject>
#include <QString>

namespace ad {

// 带图标的条目：目录里缓存一份（图标不在协议头里，避免信号携带 QPixmap 拷贝）
struct CatalogEntry {
    AppEntry app;
    QIcon icon;
};

class AppCatalog : public QObject {
    Q_OBJECT
public:
    explicit AppCatalog(QObject *parent = nullptr);

    void attach(DeviceSession *session);         // 一台设备的目录（自动拉列表 + 图标）
    const QList<CatalogEntry> &entries() const { return m_entries; }
    bool loading() const { return m_loading; }
    QString deviceSerial() const { return m_serial; }

    // 搜索：子串匹配标签/包名（拼音匹配在 P4 之后补，桌面端有系统输入法问题小）
    QList<CatalogEntry> filter(const QString &text) const;
    const CatalogEntry *find(const QString &pkg, int userId = 0) const;

signals:
    void updated();

private:
    void onAppsLoaded(const QString &serial, int userId, const QList<ad::AppEntry> &apps);
    void onIconLoaded(const QString &pkg, const QByteArray &png);
    void requestMissingIcons();
    QString cachePath(const QString &pkg, int userId) const;

    DeviceSession *m_session = nullptr;
    QString m_serial;
    QList<CatalogEntry> m_entries;
    QHash<QString, int> m_index;                 // key → entries 下标
    QHash<QString, QList<AppEntry>> m_byUser;    // 各 user 的原始列表（多 user 合并展示）
    QHash<QString, bool> m_iconRequested;
    bool m_loading = false;
};

} // namespace ad