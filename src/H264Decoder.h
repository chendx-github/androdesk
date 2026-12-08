// H264Decoder —— 设备端 MediaCodec 编出来的 H.264 在 PC 上的解码器（ffmpeg）。
//
// 为什么先走"解码到 QImage"而不是直接上 GPU 纹理：
//   先把正确性（几何/时序/丢帧策略）跑通，再把最后一跳换成零拷贝纹理。
//   1080x1440@60 软解在 i9 上单核占用很低，且 sw 路径不受 NVDEC/VAAPI 驱动差异影响，
//   是最容易定位问题的基线。
//
// 低延迟要点（与设备端编码参数对应）：
//   · AV_CODEC_FLAG_LOW_DELAY：不缓冲帧等待重排
//   · thread_count=1（Baseline 无 B 帧 → 帧级并行本来就没意义，只会引入排队延迟）
//   · 不自己攒包：一个 NAL access unit = 一个 AVPacket，来一个解一个
#pragma once

#include <QByteArray>
#include <QImage>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

namespace ad {

class H264Decoder {
public:
    H264Decoder() = default;
    ~H264Decoder();

    H264Decoder(const H264Decoder &) = delete;
    H264Decoder &operator=(const H264Decoder &) = delete;

    // csd = SPS+PPS（MediaCodec 的 csd-0 + csd-1，已是 Annex-B 起始码格式）
    bool open(const QByteArray &csd);
    bool ready() const { return m_ctx != nullptr; }

    // 解一个 access unit；没有产出帧时返回 null（首帧等 IDR 是正常的）
    QImage decode(const QByteArray &annexb);

    int width() const { return m_width; }
    int height() const { return m_height; }
    quint64 framesDecoded() const { return m_decoded; }
    quint64 errors() const { return m_errors; }
    double lastDecodeUs() const { return m_lastUs; }
    // 其中「解码」与「色彩转换(BGRA)」分开计：P6 如果拿掉 sws_scale，省的就是这一项
    double lastConvertUs() const { return m_lastConvertUs; }
    void reset();
    // 换分辨率（CSD 变了）时彻底重建解码器：extradata 里写着 SPS，改不了，只能重开
    void close();

private:
    bool configure(const QByteArray &csd);

    AVCodecContext *m_ctx = nullptr;
    SwsContext *m_sws = nullptr;
    AVFrame *m_frame = nullptr;
    AVFrame *m_swFrame = nullptr;
    QByteArray m_rgb;
    int m_width = 0, m_height = 0;
    quint64 m_decoded = 0;
    quint64 m_errors = 0;
    double m_lastUs = 0;
    double m_lastConvertUs = 0;
    qint64 m_ptsBase = -1;
};

} // namespace ad