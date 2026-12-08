#include "H264Decoder.h"

#include <QElapsedTimer>
#include <QDebug>

#include <chrono>

extern "C" {
#include <libavutil/avutil.h>
#include <libavutil/opt.h>
}

namespace ad {

H264Decoder::~H264Decoder() {
    if (m_sws) sws_freeContext(m_sws);
    if (m_frame) av_frame_free(&m_frame);
    if (m_swFrame) av_frame_free(&m_swFrame);
    if (m_ctx) avcodec_free_context(&m_ctx);
}

bool H264Decoder::open(const QByteArray &csd) {
    if (m_ctx) return true;
    return configure(csd);
}

bool H264Decoder::configure(const QByteArray &csd) {
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (!codec) {
        qWarning() << "ffmpeg: 找不到 h264 解码器";
        return false;
    }
    m_ctx = avcodec_alloc_context3(codec);
    if (!m_ctx) return false;

    m_ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;      // 不等重排缓冲
    m_ctx->thread_count = 1;                     // 帧级并行会引入 1~2 帧延迟
    m_ctx->flags2 |= AV_CODEC_FLAG2_FAST;

    if (!csd.isEmpty()) {
        m_ctx->extradata = static_cast<uint8_t *>(av_malloc(csd.size() + AV_INPUT_BUFFER_PADDING_SIZE));
        memcpy(m_ctx->extradata, csd.constData(), size_t(csd.size()));
        m_ctx->extradata_size = csd.size();
    }

    if (avcodec_open2(m_ctx, codec, nullptr) < 0) {
        qWarning() << "ffmpeg: avcodec_open2 失败";
        avcodec_free_context(&m_ctx);
        return false;
    }
    m_frame = av_frame_alloc();
    m_swFrame = av_frame_alloc();
    qInfo() << QStringLiteral("h264 decoder opened csd=%1B").arg(csd.size());
    return true;
}

void H264Decoder::close() {
    if (m_sws) { sws_freeContext(m_sws); m_sws = nullptr; }
    if (m_frame) av_frame_free(&m_frame);
    if (m_swFrame) av_frame_free(&m_swFrame);
    if (m_ctx) avcodec_free_context(&m_ctx);
    m_rgb.clear();
    m_width = m_height = 0;
    m_ptsBase = -1;
}

void H264Decoder::reset() {
    if (m_ctx) avcodec_flush_buffers(m_ctx);
    m_ptsBase = -1;
}

QImage H264Decoder::decode(const QByteArray &annexb) {
    if (!m_ctx || annexb.isEmpty()) return {};

    QElapsedTimer t;
    t.start();

    AVPacket *pkt = av_packet_alloc();
    pkt->data = reinterpret_cast<uint8_t *>(const_cast<char *>(annexb.constData()));
    pkt->size = annexb.size();
    pkt->pts = AV_NOPTS_VALUE;      // 时序由到达时间决定：我们是实时流，不用设备 pts 做缓冲判断
    pkt->dts = AV_NOPTS_VALUE;

    QImage out;
    int ret = avcodec_send_packet(m_ctx, pkt);
    if (ret < 0) {
        ++m_errors;
    } else {
        while (ret >= 0) {
            ret = avcodec_receive_frame(m_ctx, m_frame);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
            if (ret < 0) {
                ++m_errors;
                break;
            }
            ++m_decoded;
            if (m_width != m_frame->width || m_height != m_frame->height || !m_sws) {
                if (m_sws) sws_freeContext(m_sws);
                m_width = m_frame->width;
                m_height = m_frame->height;
                m_sws = sws_getContext(m_width, m_height, AVPixelFormat(m_frame->format),
                                       m_width, m_height, AV_PIX_FMT_BGRA,
                                       SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
                av_image_fill_arrays(m_swFrame->data, m_swFrame->linesize,
                                     nullptr, AV_PIX_FMT_BGRA, m_width, m_height, 1);
                m_rgb.resize(m_width * m_height * 4);
                qInfo().noquote() << QStringLiteral("h264 输出格式 %1x%2 fmt=%3")
                                         .arg(m_width).arg(m_height).arg(m_frame->format);
            }
            m_swFrame->data[0] = reinterpret_cast<uint8_t *>(m_rgb.data());
            m_swFrame->linesize[0] = m_width * 4;
            const auto c0 = std::chrono::steady_clock::now();
            sws_scale(m_sws, m_frame->data, m_frame->linesize, 0, m_height,
                      m_swFrame->data, m_swFrame->linesize);
            m_lastConvertUs = std::chrono::duration<double, std::micro>(
                                  std::chrono::steady_clock::now() - c0)
                                  .count();
            // QImage 直接引用我们的缓冲（下次 decode 前有效；调用方必须立刻用掉或深拷贝）
            out = QImage(reinterpret_cast<uchar *>(m_rgb.data()), m_width, m_height,
                         m_width * 4, QImage::Format_ARGB32_Premultiplied);
        }
    }
    av_packet_free(&pkt);
    m_lastUs = double(t.nsecsElapsed()) / 1000.0;
    return out;
}

} // namespace ad