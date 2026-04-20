// Signo: FFmpeg decoder thread
// Decodes video into YUV420p/YUVA420p frames and pushes to ring buffer
#pragma once

#include "frame_ring.h"
#include <atomic>
#include <thread>
#include <string>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libswscale/swscale.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libavutil/time.h>
}

struct DecoderState {
    std::string          path;
    FrameRing<16>        ring;       // 16-slot ring buffer
    std::atomic<bool>    running{false};
    std::atomic<bool>    finished{false};
    std::atomic<bool>    looping{true};
    std::atomic<bool>    has_alpha{false};
    std::atomic<int>     vid_width{0};
    std::atomic<int>     vid_height{0};
    std::atomic<double>  duration_sec{0.0};
    std::atomic<double>  fps{0.0};
    std::thread          thread;

    void start(const char* file_path) {
        stop();
        path = file_path;
        running.store(true);
        finished.store(false);
        ring.clear();
        thread = std::thread(&DecoderState::decode_loop, this);
    }

    void stop() {
        running.store(false);
        if (thread.joinable()) thread.join();
        ring.clear();
    }

    ~DecoderState() { stop(); }

private:
    void decode_loop() {
        AVFormatContext* fmt_ctx = nullptr;
        if (avformat_open_input(&fmt_ctx, path.c_str(), nullptr, nullptr) < 0) {
            finished.store(true);
            return;
        }
        if (avformat_find_stream_info(fmt_ctx, nullptr) < 0) {
            avformat_close_input(&fmt_ctx);
            finished.store(true);
            return;
        }

        int video_idx = -1;
        for (unsigned i = 0; i < fmt_ctx->nb_streams; i++) {
            if (fmt_ctx->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
                video_idx = (int)i;
                break;
            }
        }
        if (video_idx < 0) {
            avformat_close_input(&fmt_ctx);
            finished.store(true);
            return;
        }

        AVStream* stream = fmt_ctx->streams[video_idx];
        const AVCodec* codec = avcodec_find_decoder(stream->codecpar->codec_id);
        if (!codec) {
            avformat_close_input(&fmt_ctx);
            finished.store(true);
            return;
        }

        AVCodecContext* codec_ctx = avcodec_alloc_context3(codec);
        avcodec_parameters_to_context(codec_ctx, stream->codecpar);
        codec_ctx->thread_count = 0; // auto thread count
        codec_ctx->thread_type = FF_THREAD_FRAME | FF_THREAD_SLICE;

        if (avcodec_open2(codec_ctx, codec, nullptr) < 0) {
            avcodec_free_context(&codec_ctx);
            avformat_close_input(&fmt_ctx);
            finished.store(true);
            return;
        }

        int w = codec_ctx->width;
        int h = codec_ctx->height;
        vid_width.store(w);
        vid_height.store(h);

        // Detect alpha via pixel format descriptor flag (covers all formats)
        const AVPixFmtDescriptor* pix_desc = av_pix_fmt_desc_get(codec_ctx->pix_fmt);
        bool alpha = (pix_desc && (pix_desc->flags & AV_PIX_FMT_FLAG_ALPHA));
        has_alpha.store(alpha);

        AVPixelFormat target_fmt = alpha ? AV_PIX_FMT_YUVA420P : AV_PIX_FMT_YUV420P;
        SwsContext* sws = sws_getContext(w, h, codec_ctx->pix_fmt,
                                         w, h, target_fmt,
                                         SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);

        // Duration and FPS
        if (fmt_ctx->duration > 0)
            duration_sec.store((double)fmt_ctx->duration / AV_TIME_BASE);
        if (stream->avg_frame_rate.den > 0)
            fps.store(av_q2d(stream->avg_frame_rate));

        AVFrame* frame = av_frame_alloc();
        AVFrame* yuv_frame = av_frame_alloc();
        yuv_frame->format = target_fmt;
        yuv_frame->width = w;
        yuv_frame->height = h;
        av_image_alloc(yuv_frame->data, yuv_frame->linesize, w, h, target_fmt, 32);

        AVPacket* pkt = av_packet_alloc();

        double time_base = av_q2d(stream->time_base);

        while (running.load(std::memory_order_relaxed)) {
            int ret = av_read_frame(fmt_ctx, pkt);
            if (ret < 0) {
                // EOF or error — loop by seeking back to start (PTS resets to 0)
                if (looping.load() && ret == AVERROR_EOF) {
                    av_seek_frame(fmt_ctx, video_idx, 0, AVSEEK_FLAG_BACKWARD);
                    avcodec_flush_buffers(codec_ctx);
                    continue;
                }
                break;
            }

            if (pkt->stream_index != video_idx) {
                av_packet_unref(pkt);
                continue;
            }

            if (avcodec_send_packet(codec_ctx, pkt) < 0) {
                av_packet_unref(pkt);
                continue;
            }

            while (avcodec_receive_frame(codec_ctx, frame) == 0) {
                sws_scale(sws, frame->data, frame->linesize, 0, h,
                          yuv_frame->data, yuv_frame->linesize);

                int64_t pts_us = 0;
                if (frame->pts != AV_NOPTS_VALUE)
                    pts_us = (int64_t)(frame->pts * time_base * 1000000.0);

                // Spin-wait if ring is full (back-pressure on decoder)
                while (running.load(std::memory_order_relaxed) &&
                       !ring.push((const uint8_t* const*)yuv_frame->data,
                                  yuv_frame->linesize, w, h, pts_us, alpha)) {
                    std::this_thread::sleep_for(std::chrono::microseconds(500));
                }

                if (!running.load(std::memory_order_relaxed)) break;
            }

            av_packet_unref(pkt);
        }

        av_packet_free(&pkt);
        av_freep(&yuv_frame->data[0]);
        av_frame_free(&yuv_frame);
        av_frame_free(&frame);
        sws_freeContext(sws);
        avcodec_free_context(&codec_ctx);
        avformat_close_input(&fmt_ctx);
        finished.store(true);
    }
};
