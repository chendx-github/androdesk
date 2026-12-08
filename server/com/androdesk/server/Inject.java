package com.androdesk.server;

import android.os.SystemClock;
import android.util.Log;
import android.view.InputDevice;
import android.view.KeyCharacterMap;
import android.view.KeyEvent;
import android.view.MotionEvent;

import java.lang.reflect.Method;

/**
 * 往指定 display 注入鼠标/触摸/键盘（MacDesk InputInjector 的精简版）。
 *
 * 为什么不用 `input -d`：每条 shell 命令都要新起一个 JVM（实测 ~24.5ms/次），
 * 而且不支持 hover/滚轮/按键状态；injectInputEvent 约 103µs/次。
 * shell(uid 2000) 自带 INJECT_EVENTS，app_process 里反射隐藏 API 也不受限。
 */
final class Inject {
    private static final String TAG = "AdbServer";

    private static Method inject;
    private static Object global;

    // Android 14+ 删掉了 InputManager.getInstance()，只剩 InputManagerGlobal。
    private static boolean available() {
        if (inject != null) return true;
        try {
            Class<?> c = Class.forName("android.hardware.input.InputManagerGlobal");
            Method getInstance = c.getDeclaredMethod("getInstance");
            getInstance.setAccessible(true);
            global = getInstance.invoke(null);
            inject = c.getDeclaredMethod("injectInputEvent", android.view.InputEvent.class, int.class);
            inject.setAccessible(true);
            Log.i(TAG, "InputManagerGlobal ready=" + (global != null));
            return global != null;
        } catch (Throwable t) {
            Log.e(TAG, "拿不到 InputManagerGlobal", t);
            return false;
        }
    }

    // displayId -> 本次手势的 downTime（必须 uptimeMillis 基准，且整条手势共用）
    private static final android.util.LongSparseArray<Long> DOWN_TIMES = new android.util.LongSparseArray<>();

    private static Method setDisplayId;

    private static void setDisplay(android.view.InputEvent ev, int displayId) {
        try {
            if (setDisplayId == null) {
                setDisplayId = android.view.InputEvent.class.getMethod("setDisplayId", int.class);
                setDisplayId.setAccessible(true);
            }
            setDisplayId.invoke(ev, displayId);
        } catch (Throwable t) {
            Log.w(TAG, "setDisplayId 失败", t);
        }
    }

    /** mode: 0 = ASYNC，1 = WAIT_FOR_FINISH（触摸用同步，避免事件被合并丢弃） */
    private static boolean send(android.view.InputEvent ev, int mode) {
        try {
            if (!available()) return false;
            Object r = inject.invoke(global, ev, mode);
            return r instanceof Boolean && (Boolean) r;
        } catch (Throwable t) {
            Log.w(TAG, "注入失败", t);
            return false;
        } finally {
            if (ev instanceof MotionEvent) {
                try {
                    ((MotionEvent) ev).recycle();
                } catch (Throwable ignore) {
                }
            }
        }
    }

    /** action: 0=down 1=move 2=up */
    static boolean touch(int displayId, int action, float x, float y, long downTimeIgnored) {
        int a = action == 0 ? MotionEvent.ACTION_DOWN
                : action == 1 ? MotionEvent.ACTION_MOVE : MotionEvent.ACTION_UP;
        long now = SystemClock.uptimeMillis();
        // downTime 必须与 DOWN 那次一致、且是 uptimeMillis 基准（PC 给的 epoch 毫秒只作日志用）
        long down;
        if (action == 0) {
            down = now;
            DOWN_TIMES.put((long) displayId, down);
        } else {
            Long cached = DOWN_TIMES.get((long) displayId);
            down = cached != null ? cached : now;
        }
        MotionEvent ev = MotionEvent.obtain(down, now, a, x, y, 0);
        ev.setSource(InputDevice.SOURCE_TOUCHSCREEN);
        setDisplay(ev, displayId);
        return send(ev, 1);
    }

    /**
     * 多指（捏合/双指缩放）。
     * action 的高位编码 pointer index：POINTER_DOWN = ACTION_POINTER_DOWN | (index << SHIFT)
     */
    static boolean touchMulti(int displayId, int action, int actionIndex, int[] ids,
                              float[] xs, float[] ys, long downTime) {
        int n = ids.length;
        if (n == 0) return false;
        int a;
        switch (action) {
            case 0: a = MotionEvent.ACTION_DOWN; break;
            case 1: a = MotionEvent.ACTION_MOVE; break;
            case 2: a = MotionEvent.ACTION_UP; break;
            case 5: a = MotionEvent.ACTION_POINTER_DOWN
                    | (actionIndex << MotionEvent.ACTION_POINTER_INDEX_SHIFT); break;
            case 6: a = MotionEvent.ACTION_POINTER_UP
                    | (actionIndex << MotionEvent.ACTION_POINTER_INDEX_SHIFT); break;
            default: return false;
        }
        MotionEvent.PointerProperties[] pp = new MotionEvent.PointerProperties[n];
        MotionEvent.PointerCoords[] pc = new MotionEvent.PointerCoords[n];
        for (int i = 0; i < n; i++) {
            pp[i] = new MotionEvent.PointerProperties();
            pp[i].id = ids[i];
            pp[i].toolType = MotionEvent.TOOL_TYPE_FINGER;
            pc[i] = new MotionEvent.PointerCoords();
            pc[i].x = xs[i];
            pc[i].y = ys[i];
            pc[i].pressure = 1f;
            pc[i].size = 1f;
        }
        long now = SystemClock.uptimeMillis();
        long down = downTime <= 0 ? now : downTime;
        MotionEvent ev = MotionEvent.obtain(down, now, a, n, pp, pc, 0, 0, 1f, 1f, 0, 0,
                InputDevice.SOURCE_TOUCHSCREEN, 0);
        setDisplay(ev, displayId);
        return send(ev, 1);
    }

    /**
     * 文本注入：把一串 ASCII 文本按 KeyCharacterMap 展开成按键事件（scrcpy 的 injectText 同款）。
     * 为什么要它：主机侧输入法（fcitx）组字完成后只给文本、不给按键；没有这条，中文/带修饰的
     * 输入永远进不了 App。CJK 字符在 VIRTUAL_KEYBOARD 里通常无映射 → 返回 false，
     * 那种情况只能靠设备侧输入法（显示策略 LOCAL，候选条在窗口里可见）。
     */
    static boolean text(int displayId, String text) {
        android.view.KeyCharacterMap map =
                android.view.KeyCharacterMap.load(android.view.KeyCharacterMap.VIRTUAL_KEYBOARD);
        boolean all = true;
        for (char c : text.toCharArray()) {
            android.view.KeyEvent[] events = map.getEvents(new char[]{c});
            if (events == null) {
                all = false;
                Log.w(TAG, "文本注入：字符无映射 u+" + Integer.toHexString(c));
                continue;
            }
            for (android.view.KeyEvent src : events) {
                long now = android.os.SystemClock.uptimeMillis();
                android.view.KeyEvent ev = new android.view.KeyEvent(now, now, src.getAction(),
                        src.getKeyCode(), 0, src.getMetaState(), 0,
                        android.view.KeyEvent.FLAG_FROM_SYSTEM,
                        android.view.InputDevice.SOURCE_KEYBOARD);
                setDisplay(ev, displayId);
                if (!send(ev, 0)) all = false;
            }
        }
        return all;
    }

    // 反射拿 MotionEvent#setActionButton（隐藏 API）：BUTTON_PRESS/RELEASE 必须带上
    // "是哪个按钮"，否则 Chrome 之类只认 actionButton，点了没反应（scrcpy issue #3635）。
    private static Method setActionButton;

    private static void setActionButton(MotionEvent ev, int actionButton) {
        try {
            if (setActionButton == null) {
                setActionButton = MotionEvent.class.getMethod("setActionButton", int.class);
                setActionButton.setAccessible(true);
            }
            setActionButton.invoke(ev, actionButton);
        } catch (Throwable t) {
            Log.w(TAG, "setActionButton 失败", t);
        }
    }

    /**
     * 鼠标/触摸式指针事件。语义对齐 scrcpy 的 Controller.injectTouch / injectScroll：
     *   · hover 以及"非主键按下"用 SOURCE_MOUSE + TOOL_TYPE_MOUSE；
     *   · 只有主键（或没按键）时按 SOURCE_TOUCHSCREEN + TOOL_TYPE_FINGER 发（buttons 强制清零）——
     *     这就是为什么鼠标左键 = 一次真正的点击，触摸类 App 也能用；
     *   · MOUSE 源上：第一个按钮按下先补 ACTION_DOWN，再发 ACTION_BUTTON_PRESS；
     *     释放发 ACTION_BUTTON_RELEASE，buttons 归零后再补 ACTION_UP；
     *   · 滚轮是独立的 ACTION_SCROLL（AXIS_VSCROLL/AXIS_HSCROLL），source 固定 SOURCE_MOUSE。
     *
     * @param actionButton 本次按下/释放的是哪个按钮；主机不给就传 buttonState（兼容旧主机）
     * @param action 0=hover 1=down 2=up 3=move(拖拽) 4=scroll
     */
    static boolean mouse(int displayId, int action, float x, float y, int buttonState,
                         int metaState, float vscroll, float hscroll, int actionButton) {
        long now = SystemClock.uptimeMillis();
        if (action == 4) return scroll(displayId, x, y, buttonState, vscroll, hscroll);

        int a;
        switch (action) {
            case 0: a = MotionEvent.ACTION_HOVER_MOVE; break;
            case 1: a = MotionEvent.ACTION_DOWN; break;
            case 2: a = MotionEvent.ACTION_UP; break;
            case 3: a = MotionEvent.ACTION_MOVE; break;
            default: return false;
        }

        boolean activeSecondaryButtons =
                ((actionButton | buttonState) & ~MotionEvent.BUTTON_PRIMARY) != 0;
        int source;
        int toolType;
        if (action == 0 || activeSecondaryButtons) {
            source = InputDevice.SOURCE_MOUSE;
            toolType = MotionEvent.TOOL_TYPE_MOUSE;
        } else {
            source = InputDevice.SOURCE_TOUCHSCREEN;
            toolType = MotionEvent.TOOL_TYPE_FINGER;
            buttonState = 0;            // 触摸事件不能带按钮位
        }

        MotionEvent.PointerProperties pp = new MotionEvent.PointerProperties();
        pp.id = 0;
        pp.toolType = toolType;
        MotionEvent.PointerCoords pc = new MotionEvent.PointerCoords();
        pc.x = x;
        pc.y = y;
        pc.pressure = 1f;
        pc.size = 1f;

        // downTime 整条手势共用（DOWN 时记，UP 用同一个），否则 App 会当成两次独立手势
        long down;
        if (a == MotionEvent.ACTION_DOWN) {
            down = now;
            DOWN_TIMES.put((long) displayId, down);
        } else {
            Long cached = DOWN_TIMES.get((long) displayId);
            down = cached != null ? cached : now;
        }

        // 鼠标源的按下/抬起不直接发 ACTION_DOWN/UP，而是按 scrcpy 的按钮语义拆成
        // ACTION_DOWN(+BUTTON_PRESS) / BUTTON_RELEASE(+ACTION_UP)——Chrome 只认这套。
        if (source == InputDevice.SOURCE_MOUSE && a == MotionEvent.ACTION_DOWN) {
            if (actionButton == buttonState) {
                // 第一个按钮按下：先补一条 ACTION_DOWN，让系统开始一次鼠标手势
                MotionEvent downEvent = MotionEvent.obtain(down, now, MotionEvent.ACTION_DOWN, 1,
                        new MotionEvent.PointerProperties[]{pp},
                        new MotionEvent.PointerCoords[]{pc},
                        0, buttonState, 1f, 1f, 0, 0, source, 0);
                setDisplay(downEvent, displayId);
                if (!send(downEvent, 0)) return false;
            }
            MotionEvent pressEvent = MotionEvent.obtain(down, now, MotionEvent.ACTION_BUTTON_PRESS, 1,
                    new MotionEvent.PointerProperties[]{pp},
                    new MotionEvent.PointerCoords[]{pc},
                    0, buttonState, 1f, 1f, 0, 0, source, 0);
            setActionButton(pressEvent, actionButton);
            setDisplay(pressEvent, displayId);
            // 日志给验收/排查用（grep press）：BUTTON_PRESS 到底发没发、带的哪个按钮
            Log.i(TAG, "mouse press display=" + displayId + " actionButton=" + actionButton
                    + " buttons=" + buttonState);
            return send(pressEvent, 0);
        }

        if (source == InputDevice.SOURCE_MOUSE && a == MotionEvent.ACTION_UP) {
            MotionEvent releaseEvent = MotionEvent.obtain(down, now, MotionEvent.ACTION_BUTTON_RELEASE, 1,
                    new MotionEvent.PointerProperties[]{pp},
                    new MotionEvent.PointerCoords[]{pc},
                    0, buttonState, 1f, 1f, 0, 0, source, 0);
            setActionButton(releaseEvent, actionButton);
            setDisplay(releaseEvent, displayId);
            Log.i(TAG, "mouse release display=" + displayId + " actionButton=" + actionButton
                    + " buttons=" + buttonState);
            if (!send(releaseEvent, 0)) return false;
            if (buttonState == 0) {
                // 最后一个按钮释放：补 ACTION_UP 结束手势
                MotionEvent upEvent = MotionEvent.obtain(down, now, MotionEvent.ACTION_UP, 1,
                        new MotionEvent.PointerProperties[]{pp},
                        new MotionEvent.PointerCoords[]{pc},
                        0, buttonState, 1f, 1f, 0, 0, source, 0);
                setDisplay(upEvent, displayId);
                return send(upEvent, 0);
            }
            return true;
        }

        MotionEvent ev = MotionEvent.obtain(down, now, a, 1,
                new MotionEvent.PointerProperties[]{pp},
                new MotionEvent.PointerCoords[]{pc},
                metaState, buttonState, 1f, 1f, 0, 0, source, 0);
        setDisplay(ev, displayId);
        return send(ev, 0);
    }

    /** 滚轮：独立事件，source 固定 SOURCE_MOUSE（scrcpy 的 injectScroll 同款）。 */
    private static boolean scroll(int displayId, float x, float y, int buttonState,
                                  float vscroll, float hscroll) {
        MotionEvent.PointerProperties pp = new MotionEvent.PointerProperties();
        pp.id = 0;
        pp.toolType = MotionEvent.TOOL_TYPE_MOUSE;
        MotionEvent.PointerCoords pc = new MotionEvent.PointerCoords();
        pc.x = x;
        pc.y = y;
        pc.pressure = 1f;
        pc.size = 1f;
        pc.setAxisValue(MotionEvent.AXIS_VSCROLL, vscroll);
        pc.setAxisValue(MotionEvent.AXIS_HSCROLL, hscroll);
        long now = SystemClock.uptimeMillis();
        Long cached = DOWN_TIMES.get((long) displayId);
        long down = cached != null ? cached : now;
        MotionEvent ev = MotionEvent.obtain(down, now, MotionEvent.ACTION_SCROLL, 1,
                new MotionEvent.PointerProperties[]{pp},
                new MotionEvent.PointerCoords[]{pc},
                0, buttonState, 1f, 1f, 0, 0, InputDevice.SOURCE_MOUSE, 0);
        setDisplay(ev, displayId);
        return send(ev, 0);
    }

    /**
     * 键盘。先试 uhid 真键盘，没有 HID usage 的键（返回/音量/媒体）再退回注入。
     *
     * @param repeat 主机的重复计数（scrcpy 的 forward_key_repeat）；uhid 分支忽略它，
     *               注入分支按原样放进 KeyEvent（deviceId 用 VIRTUAL_KEYBOARD，与 scrcpy 一致）
     */
    static boolean key(int displayId, int action, int keyCode, int metaState, int repeat) {
        // 这块屏有 uhid 真键盘就走它：系统会把按键当成"外接键盘"，输入法不再弹全屏软键盘，
        // Shift/组合键行为与真实键盘一致。
        if (Uhid.key(displayId, keyCode, action, repeat)) return true;
        int a = action == 0 ? KeyEvent.ACTION_DOWN : KeyEvent.ACTION_UP;
        long now = SystemClock.uptimeMillis();
        KeyEvent ev = new KeyEvent(now, now, a, keyCode, repeat, metaState,
                KeyCharacterMap.VIRTUAL_KEYBOARD, 0, 0, InputDevice.SOURCE_KEYBOARD);
        setDisplay(ev, displayId);
        // 日志给验收用（grep repeat）：注入路径的 repeat 是否真的递增，一看就知道
        Log.d(TAG, "key inject display=" + displayId + " keyCode=" + keyCode
                + " action=" + action + " repeat=" + repeat + " meta=" + metaState);
        return send(ev, 0);
    }
}