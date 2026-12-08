// AppEntry —— 可启动 App 的最小描述。
//
// 单独一个头是为了让 DeviceSession 的信号能携带它，而不必依赖 AppCatalog
// （AppCatalog 反过来依赖 DeviceSession，放一起就成了循环包含）。
#pragma once

#include <QMetaType>
#include <QString>

namespace ad {

struct AppEntry {
    QString pkg;
    QString activity;
    QString label;
    int userId = 0;
    QString deviceSerial;
    QString key() const { return QStringLiteral("%1@%2").arg(pkg).arg(userId); }
};

} // namespace ad

Q_DECLARE_METATYPE(ad::AppEntry)
Q_DECLARE_METATYPE(QList<ad::AppEntry>)
