package com.androdesk.probe;

import android.app.Activity;
import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Path;
import android.os.Bundle;
import android.util.Log;
import android.util.SparseArray;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowManager;

import java.util.ArrayList;
import java.util.List;

/**
 * androdesk 自己的触摸探针（**不依赖宿主机上任何已装 App**）。
 *
 * <p>做三件事：
 * <ol>
 *   <li>把收到的每个 MotionEvent 打进 logcat（tag {@code AdskProbe}），字段固定 key=value；</li>
 *   <li>把**每根手指的轨迹画出来**（不同颜色）+ 当前两指间距，肉眼就能看出"捏合有没有真的进来"；</li>
 *   <li>画 100px 网格与中心十字，便于判断落点位置。</li>
 * </ol>
 *
 * <p>为什么需要它：宿主的触摸映射（{@code Geometry.cpp::slotToGuest}）与多指注入（MULTI）都曾出过
 * "看着发了、其实 App 收不到/收到的是错点"的问题，这里给出设备侧的**事实源**。
 */
public class ProbeActivity extends Activity {

    static final String TAG = "AdskProbe";

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        setContentView(new ProbeView(this));
    }

    static final class ProbeView extends View {
        private final Paint grid = new Paint();
        private final Paint axis = new Paint();
        private final Paint text = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint pathPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint dot = new Paint(Paint.ANTI_ALIAS_FLAG);
        /** 每根手指一条轨迹：id → 点列表（只保留当前这次手势的）。 */
        private final SparseArray<List<float[]>> paths = new SparseArray<>();
        private int downs = 0;
        private float span = -1;
        private static final int[] COLORS = {
                0xFFFF5B5B, 0xFF4FC3F7, 0xFF9CCC65, 0xFFFFD54F, 0xFFBA68C8, 0xFF4DD0E1,
        };

        ProbeView(Context c) {
            super(c);
            grid.setColor(Color.argb(60, 255, 255, 255));
            grid.setStrokeWidth(1f);
            axis.setColor(Color.argb(160, 120, 200, 255));
            axis.setStrokeWidth(2f);
            text.setColor(Color.WHITE);
            text.setTextSize(28f);
            dot.setColor(Color.argb(230, 255, 90, 90));
            pathPaint.setStyle(Paint.Style.STROKE);
            pathPaint.setStrokeWidth(6f);
            pathPaint.setStrokeCap(Paint.Cap.ROUND);
        }

        @Override
        protected void onSizeChanged(int w, int h, int ow, int oh) {
            super.onSizeChanged(w, h, ow, oh);
            android.view.Display d = getDisplay();
            Log.i(TAG, "ready display=" + (d == null ? -1 : d.getDisplayId())
                    + " size=" + w + "x" + h
                    + " rot=" + (d == null ? -1 : d.getRotation()));
        }

        @Override
        protected void onDraw(Canvas c) {
            c.drawColor(Color.rgb(12, 14, 20));
            final int w = getWidth(), h = getHeight();
            for (int x = 100; x < w; x += 100) c.drawLine(x, 0, x, h, grid);
            for (int y = 100; y < h; y += 100) c.drawLine(0, y, w, y, grid);
            c.drawLine(w / 2f, 0, w / 2f, h, axis);
            c.drawLine(0, h / 2f, w, h / 2f, axis);

            // 每根手指的轨迹
            for (int i = 0; i < paths.size(); ++i) {
                final int id = paths.keyAt(i);
                final List<float[]> pts = paths.valueAt(i);
                pathPaint.setColor(COLORS[i % COLORS.length]);
                if (pts.size() >= 2) {
                    Path p = new Path();
                    p.moveTo(pts.get(0)[0], pts.get(0)[1]);
                    for (int k = 1; k < pts.size(); ++k) p.lineTo(pts.get(k)[0], pts.get(k)[1]);
                    c.drawPath(p, pathPaint);
                }
                if (!pts.isEmpty()) {
                    float[] last = pts.get(pts.size() - 1);
                    dot.setColor(COLORS[i % COLORS.length]);
                    c.drawCircle(last[0], last[1], 18f, dot);
                    c.drawText("p" + id, last[0] + 22, last[1] - 12, text);
                }
            }
            // 两指之间的连线 + 实时间距（捏合的核心指标）
            if (paths.size() >= 2) {
                List<float[]> a = paths.valueAt(0), b = paths.valueAt(1);
                if (!a.isEmpty() && !b.isEmpty()) {
                    float[] pa = a.get(a.size() - 1), pb = b.get(b.size() - 1);
                    c.drawLine(pa[0], pa[1], pb[0], pb[1], axis);
                }
            }

            c.drawText("probe " + w + "x" + h, 24, 48, text);
            c.drawText("downs=" + downs + "  ptrs=" + paths.size(), 24, 88, text);
            c.drawText(span >= 0 ? ("span=" + (int) span) : "span=--", 24, 128, text);
        }

        @Override
        public boolean onTouchEvent(MotionEvent e) {
            final int act = e.getActionMasked();
            final String name = act == MotionEvent.ACTION_DOWN ? "down"
                    : (act == MotionEvent.ACTION_MOVE ? "move"
                    : (act == MotionEvent.ACTION_UP ? "up"
                    : (act == MotionEvent.ACTION_POINTER_DOWN ? "pdown"
                    : (act == MotionEvent.ACTION_POINTER_UP ? "pup" : "act" + act))));

            if (act == MotionEvent.ACTION_DOWN) {
                paths.clear();
                ++downs;
                span = -1;
            }
            // 记录本帧所有指针
            for (int i = 0; i < e.getPointerCount(); ++i) {
                final int id = e.getPointerId(i);
                List<float[]> pts = paths.get(id);
                if (pts == null) {
                    pts = new ArrayList<>();
                    paths.put(id, pts);
                }
                pts.add(new float[]{e.getX(i), e.getY(i)});
                if (pts.size() > 4000) pts.remove(0);   // 防内存无上限
            }
            if (e.getPointerCount() >= 2) {
                final float dx = e.getX(1) - e.getX(0);
                final float dy = e.getY(1) - e.getY(0);
                span = (float) Math.hypot(dx, dy);
            }

            StringBuilder sb = new StringBuilder();
            for (int i = 0; i < e.getPointerCount(); ++i) {
                sb.append(" p").append(e.getPointerId(i)).append("=")
                  .append((int) e.getX(i)).append(",").append((int) e.getY(i));
            }
            Log.i(TAG, name + " x=" + (int) e.getX() + " y=" + (int) e.getY()
                    + " ptrs=" + e.getPointerCount() + sb
                    + (span >= 0 ? (" span=" + (int) span) : "")
                    + " dt=" + e.getDownTime() + " et=" + e.getEventTime()
                    + " age=" + (e.getEventTime() - e.getDownTime())
                    + " src=0x" + Integer.toHexString(e.getSource())
                    + " hasFocus=" + hasWindowFocus());
            invalidate();
            return true;
        }
    }
}
