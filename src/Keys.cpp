#include "Keys.h"

#include <QChar>
#include <QGuiApplication>
#include <Qt>

namespace ad {

// Qt 键位 → Android KEYCODE 的映射表。
// 为什么以 Qt::Key 为主、而不是用 e->text() 推：Ctrl+A 这类组合键的 text 是控制字符
// （"\x01"），用 text 推会全部落空 —— 之前 Ctrl 组合键不生效一半就是这个原因。
static int keyByQtKey(int key) {
    switch (key) {
    // 修饰键：必须作为**独立的按键事件**发给设备，Android 输入法就是靠真实的
    // KEYCODE_SHIFT_LEFT 事件来切中英文的（只带 metaState 它收不到）
    case Qt::Key_Shift:     return 59;    // KEYCODE_SHIFT_LEFT
    case Qt::Key_Control:   return 113;   // KEYCODE_CTRL_LEFT
    case Qt::Key_Alt:       return 57;    // KEYCODE_ALT_LEFT
    case Qt::Key_AltGr:     return 58;    // KEYCODE_ALT_RIGHT
    case Qt::Key_Meta:      return 117;   // KEYCODE_META_LEFT
    case Qt::Key_CapsLock:  return 115;   // KEYCODE_CAPS_LOCK
    // 字母（KEYCODE_A = 29 连续）
    case Qt::Key_A: case Qt::Key_B: case Qt::Key_C: case Qt::Key_D: case Qt::Key_E:
    case Qt::Key_F: case Qt::Key_G: case Qt::Key_H: case Qt::Key_I: case Qt::Key_J:
    case Qt::Key_K: case Qt::Key_L: case Qt::Key_M: case Qt::Key_N: case Qt::Key_O:
    case Qt::Key_P: case Qt::Key_Q: case Qt::Key_R: case Qt::Key_S: case Qt::Key_T:
    case Qt::Key_U: case Qt::Key_V: case Qt::Key_W: case Qt::Key_X: case Qt::Key_Y:
    case Qt::Key_Z:         return 29 + (key - Qt::Key_A);
    // 数字（KEYCODE_0 = 7，1..9 = 8..16，不连续）
    case Qt::Key_0:         return 7;
    case Qt::Key_1: case Qt::Key_2: case Qt::Key_3: case Qt::Key_4:
    case Qt::Key_5: case Qt::Key_6: case Qt::Key_7: case Qt::Key_8:
    case Qt::Key_9:         return 8 + (key - Qt::Key_1);
    // 符号 / 空白
    case Qt::Key_Space:     return 62;
    case Qt::Key_Tab:       return 61;
    case Qt::Key_Backtab:   return 61;
    case Qt::Key_Return:    return 66;
    case Qt::Key_Enter:     return 66;
    case Qt::Key_Backspace: return 67;
    case Qt::Key_Escape:    return 111;
    case Qt::Key_Delete:    return 112;
    case Qt::Key_Insert:    return 124;
    case Qt::Key_Minus:     return 69;
    case Qt::Key_Equal:     return 70;
    case Qt::Key_BracketLeft:  return 71;
    case Qt::Key_BracketRight: return 72;
    case Qt::Key_Backslash:    return 73;
    case Qt::Key_Semicolon:    return 74;
    case Qt::Key_Apostrophe:   return 75;
    case Qt::Key_Comma:        return 55;
    case Qt::Key_Period:       return 56;
    case Qt::Key_Slash:        return 76;
    case Qt::Key_QuoteLeft:    return 68;
    case Qt::Key_At:           return 77;
    // 编辑 / 导航
    case Qt::Key_Home:      return 122;
    case Qt::Key_End:       return 123;
    case Qt::Key_PageUp:    return 92;
    case Qt::Key_PageDown:  return 93;
    case Qt::Key_Up:        return 19;
    case Qt::Key_Down:      return 20;
    case Qt::Key_Left:      return 21;
    case Qt::Key_Right:     return 22;
    case Qt::Key_Menu:      return 82;
    case Qt::Key_Print:     return 120;   // KEYCODE_SYSRQ
    // 功能键：KEYCODE_F1 = 131 … F12 = 142
    case Qt::Key_F1: case Qt::Key_F2: case Qt::Key_F3: case Qt::Key_F4:
    case Qt::Key_F5: case Qt::Key_F6: case Qt::Key_F7: case Qt::Key_F8:
    case Qt::Key_F9: case Qt::Key_F10: case Qt::Key_F11: case Qt::Key_F12:
        return 131 + (key - Qt::Key_F1);
    // Android 常用键：返回/主页/多任务（方便用 PC 键盘直接操作）
    case Qt::Key_Back:      return 4;
    case Qt::Key_HomePage:  return 3;
    case Qt::Key_VolumeUp:  return 24;
    case Qt::Key_VolumeDown: return 25;
    default: return 0;
    }
}

int qtKeyToAndroid(int key, const QString &text, int *outMeta) {
    int code = keyByQtKey(key);
    if (!code) {
        // 兜底：非 ASCII 布局下 Qt 给的 text 可能是别的东西，按字符猜一次
        const QChar ch = text.isEmpty() ? QChar() : text.at(0);
        if (ch.isLetter() && ch.unicode() < 128)
            code = 29 + (QChar(ch.toUpper()).unicode() - 'A');
        else if (ch.isDigit())
            code = ch == QLatin1Char('0') ? 7 : (8 + ch.unicode() - '1');
    }
    if (outMeta) {
        int meta = 0;
        const Qt::KeyboardModifiers m = QGuiApplication::keyboardModifiers();
        // 通用位 + LEFT 位一起给：真实硬件键盘两者都有，有些 App/输入法只看其中一边
        if (m & Qt::ShiftModifier) meta |= 0x1 | 0x40;              // SHIFT_ON | SHIFT_LEFT
        if (m & Qt::AltModifier) meta |= 0x2 | 0x10;                // ALT_ON | ALT_LEFT
        if (m & Qt::ControlModifier) meta |= 0x1000 | 0x2000;       // CTRL_ON | CTRL_LEFT
        if (m & Qt::MetaModifier) meta |= 0x10000 | 0x20000;        // META_ON | META_LEFT
        *outMeta = meta;
    }
    return code;
}

} // namespace ad
