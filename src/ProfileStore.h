// ProfileStore —— `profiles.conf` 的**唯一写入口**（带跨进程锁）。
//
// 为什么需要它：本项目是"一窗口一进程"，同一个 `profiles.conf` 会同时被
//   · 控制进程（Shell：档案 dpi/分辨率/缩放/画质/方向/输入方式…）
//   · 每个窗口子进程（Shell 的同一套槽函数 + GuestWindow 自己存窗口位置大小）
// 写。QSettings 的 INI 后端每次 setValue 都是**整文件读-改-写**，而且没有跨进程锁：
// 两个进程几乎同时写时，后写的那个会拿自己那份旧快照覆盖掉对方刚写的键。
// 典型现象就是"某个开关明明设了，重开窗口/重启程序后又变回默认"
// （锁定分辨率、画质、方向都踩过）。
//
// 所以：**所有**对 profiles.conf 的写入都必须走这里（一次锁内读完-改完-写回-落盘）。
// 读仍然可以直接用 QSettings（读不加锁不会破坏文件）。
#pragma once

#include <QHash>
#include <QString>
#include <QVariant>

namespace ad::ps {

// 单键写入
void setValue(const QString &key, const QVariant &value);

// 批量写入：一次锁内写多个键（多个键要么一起生效、要么一起失败）
void setValues(const QHash<QString, QVariant> &values);

} // namespace ad::ps