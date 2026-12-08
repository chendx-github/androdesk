// Keys —— Qt 键 → Android KEYCODE（常用子集）。
// 完整文本输入要走 IME 桥接（Android 侧的软键盘/组合输入），那是后面的事；
// 这里保证"能打字、能回车、能方向键"，桌面键盘的体验就已经站得住。
#pragma once

#include <QString>

namespace ad {

/** 返回 Android KEYCODE，0 = 无法映射；outMeta 带回修饰位。 */
int qtKeyToAndroid(int key, const QString &text, int *outMeta);

} // namespace ad
