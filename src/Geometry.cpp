#include "Geometry.h"

#include <algorithm>
#include <cmath>

namespace ad {

void texGeom(const QRectF &slot, int rot, int vw, int vh, bool cover, double out[5]) {
    const bool land = (rot & 1) == 1;
    const double visW = land ? vh : vw;
    const double visH = land ? vw : vh;
    const double scaleX = slot.width() / std::max(1.0, visW);
    const double scaleY = slot.height() / std::max(1.0, visH);
    const double sMin = std::min(scaleX, scaleY), sMax = std::max(scaleX, scaleY);
    // 两轴差 ≤0.5% 时取大的：宁可多裁不到 1px，也绝不漏一条 1px 缝（源项目同款判断）
    const double s = (sMax - sMin) <= sMax * 0.005 ? sMax : (cover ? sMax : sMin);
    out[0] = s;
    out[1] = (slot.width() - s * visW) / 2.0;
    out[2] = (slot.height() - s * visH) / 2.0;
    out[3] = visW;
    out[4] = visH;
}

QPointF slotToGuest(const QRectF &slot, int rot, int vw, int vh, bool cover, const QPointF &pt) {
    if (slot.isEmpty() || vw <= 0 || vh <= 0) return QPointF(-1, -1);
    rot = ((rot % 4) + 4) % 4;
    const bool land = (rot & 1) == 1;
    const double visW = land ? vh : vw;      // 旋转后的"逻辑屏"宽高（就是 App 自己的坐标系）
    const double visH = land ? vw : vh;
    double g[5];
    texGeom(slot, rot, vw, vh, cover, g);
    const double s = g[0], offX = g[1], offY = g[2];
    const double lx = (pt.x() - slot.left() - offX) / std::max(1e-6, s);
    const double ly = (pt.y() - slot.top() - offY) / std::max(1e-6, s);

    // ★ 关键结论（探针实测，别再"逆旋转"）：
    //   `injectInputEvent(ev.setDisplayId(id))` 走的是 InputDispatcher，**平台不会对注入坐标
    //   做任何显示旋转变换**，App 收到的就是逻辑坐标（旋转后的屏坐标系）。
    //   实测（小米 2797e550，720x1280 的 VD 锁成横屏后逻辑空间 1280x720）：
    //     注入 (1000,200) → 探针收到 x=1000 y=200
    //     注入 (200,700)  → 探针收到 x=200  y=700
    //   所以这里**必须原样返回逻辑坐标**。历史实现给奇数 rot 加了 (y, vw−x) 的
    //   "逆旋转"，等于把横屏下的每一次点击都搬到别的像素上（错位几百像素）。
    //   绘制侧仍然要旋转纹理（paintEvent 的 p.rotate），那只是"把竖着编码的 buffer 摆正"，
    //   与命中测试无关。
    if (lx < 0 || ly < 0 || lx > visW || ly > visH) return QPointF(-1, -1);   // 黑边内不注入
    return QPointF(lx, ly);
}

// slotToGuest 的正向（buffer → 槽位）：与上面四支互为反函数，用来做自检。
QPointF guestToSlot(const QRectF &slot, int rot, int vw, int vh, bool cover, const QPointF &g) {
    if (slot.isEmpty() || vw <= 0 || vh <= 0) return QPointF(-1, -1);
    double t[5];
    texGeom(slot, rot, vw, vh, cover, t);
    const double s = t[0], offX = t[1], offY = t[2];
    return QPointF(slot.left() + offX + g.x() * s, slot.top() + offY + g.y() * s);
}

// 自检：在**逻辑空间**取 5 个点 → 正向到屏幕 → 再逆回来，返回最大误差（像素）。
// 为什么保留它：绘制（paintEvent）与命中（slotToGuest）必须是同一套变换，
// 一旦哪边被改歪（本项目历史上就出过 rot=3 用错公式），日志会直接报出来。
double geometryRoundTripErrorPx(const QRectF &slot, int rot, int vw, int vh, bool cover) {
    if (slot.isEmpty() || vw <= 0 || vh <= 0) return 0.0;
    const bool land = (((rot % 4) + 4) % 4 & 1) == 1;
    const double visW = land ? vh : vw;      // 取样域要用**逻辑**宽高（旋转后）
    const double visH = land ? vw : vh;
    const QPointF probes[5] = {
        QPointF(visW * 0.5, visH * 0.5), QPointF(visW * 0.1, visH * 0.1),
        QPointF(visW * 0.9, visH * 0.1), QPointF(visW * 0.1, visH * 0.9),
        QPointF(visW * 0.9, visH * 0.9),
    };
    double worst = 0.0;
    for (const QPointF &p : probes) {
        const QPointF sp = guestToSlot(slot, rot, vw, vh, cover, p);
        const QPointF back = slotToGuest(slot, rot, vw, vh, cover, sp);
        if (back.x() < 0) continue;              // 落在黑边：这一步不参与比较
        worst = std::max(worst, std::hypot(back.x() - p.x(), back.y() - p.y()));
    }
    return worst;
}

QRectF visibleRect(const QRectF &windowRect, double margin) {
    return windowRect.adjusted(margin, margin, -margin, -margin);
}

QRectF contentSlot(const QRectF &visible) {
    // 内容区就是整个可见矩形（没有标题栏，源设计），内缩 1px 免得圆角处露底
    return visible.adjusted(1, 1, -1, -1);
}

double easeInOut(double t) {
    t = std::max(0.0, std::min(1.0, t));
    return t * t * (3.0 - 2.0 * t);
}

} // namespace ad