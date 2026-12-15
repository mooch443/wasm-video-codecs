#pragma once

// Include in one Emscripten translation unit with Asyncify enabled.
#include <emscripten.h>
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
}

// VideoDecoder and its output frames belong to the calling JS realm. A stream
// moving to another pthread must restart from a keyframe on that thread.
EM_JS(void, wvc_close, (unsigned id), {
    Module['wvcStreams']?.get(id)?.close();
});

EM_JS(int, wvc_present, (unsigned id), {
    return Module['wvcStreams']?.has(id) ? 1 : 0;
});

EM_ASYNC_JS(int, wvc_open, (unsigned id, int hevc, int width, int height, const unsigned char *extra, int size), {
    if (!globalThis.VideoDecoder || !globalThis.EncodedVideoChunk) return 0;
    const description = new Uint8Array(HEAPU8.subarray(extra, extra + size));
    const hex = n => n.toString(16).padStart(2, '0');
    let codec;
    if (hevc) {
        const profile = description[1];
        const space = ['', 'A', 'B', 'C'][profile >> 6];
        let flags = 0;
        for (let i = 0; i < 32; ++i)
            flags = (flags << 1) | ((description[2 + (i >> 3)] >> (7 - (i & 7))) & 1);
        codec = 'hvc1.' + space + (profile & 31) + '.' + (flags >>> 0).toString(16)
            + '.' + (profile & 32 ? 'H' : 'L') + description[12];
        let end = 12;
        while (end > 6 && !description[end - 1]) --end;
        for (let i = 6; i < end; ++i) codec += '.' + hex(description[i]);
    } else {
        codec = 'avc1.' + Array.from(description.subarray(1, 4), hex).join('');
    }
    const config = {codec, description, codedWidth: width, codedHeight: height,
        hardwareAcceleration: 'prefer-hardware'};
    const state = {frames: [], pending: 0, error: null, wake: null};
    state.close = () => {
        clearTimeout(state.idle);
        Module['wvcStreams'].delete(id);
        if (state.decoder.state !== 'closed') state.decoder.close();
        for (const frame of state.frames) frame.close();
        state.frames.length = 0;
    };
    try {
        if (!(await VideoDecoder.isConfigSupported(config)).supported) return 0;
        state.decoder = new VideoDecoder({
            output(frame) {
                if (state.frames.length >= 8) {
                    frame.close();
                    state.error = new Error('Unexpected WebCodecs output backlog');
                } else state.frames.push(frame);
                state.wake?.();
            },
            error(error) {
                state.error = error;
                state.wake?.();
            }
        });
        state.decoder.configure(config);
        if (!Module['wvcStreams']) Module['wvcStreams'] = new Map();
        Module['wvcStreams'].set(id, state);
        return 1;
    } catch (error) {
        if (state.decoder && state.decoder.state !== 'closed') state.decoder.close();
        return 0;
    }
});

EM_JS(int, wvc_send, (unsigned id, const unsigned char *data, int size, int key, double timestamp), {
    const state = Module['wvcStreams'].get(id);
    try {
        const bytes = HEAPU8.subarray(data, data + size);
        state.decoder.decode(new EncodedVideoChunk({type: key ? 'key' : 'delta',
            timestamp, data: bytes.buffer.growable ? new Uint8Array(bytes) : bytes}));
        ++state.pending;
        return 1;
    } catch (error) {
        return 0;
    }
});

// Return 0 for more input, 1 for I420, 2 for NV12, -1 for fallback, -2 for EOF.
// The browser reorders B-frames. Match output timestamps, never submission order.
EM_ASYNC_JS(int, wvc_receive, (unsigned id, int width, int height, double target, int drain, unsigned char *dest), {
    const state = Module['wvcStreams'].get(id);
    if (!state) return -1;
    clearTimeout(state.idle);
    let timer;
    try {
        if (drain && !state.drained) {
            await Promise.race([state.decoder.flush(), new Promise((_, reject) => {
                timer = setTimeout(reject, 3000);
            })]);
            state.drained = true;
        }
        if (!state.frames.length && !state.error && !drain && state.pending >= 8) {
            await new Promise(resolve => {
                state.wake = resolve;
                timer = setTimeout(resolve, 3000);
            });
            if (!state.frames.length) return -1;
        }
        if (state.error) return -1;
        while (state.frames.length) {
            const frame = state.frames.shift();
            --state.pending;
            try {
                if (frame.timestamp < target) continue;
                if (frame.timestamp !== target || frame.visibleRect.width !== width ||
                    frame.visibleRect.height !== height) return -1;
                const format = frame.format === 'I420' ? 1 : frame.format === 'NV12' ? 2 : 0;
                if (!format) return -1;
                const length = width * height * 3 / 2;
                if (frame.allocationSize() !== length) return -1;
                if (!state.pixels) {
                    state.pixels = new Uint8Array(length);
                    console.debug('[WebCodecs] First decoded frame', width, height, frame.format, 'prefer-hardware');
                }
                await frame.copyTo(state.pixels);
                HEAPU8.set(state.pixels, dest);
                return format;
            } finally {
                frame.close();
            }
        }
        return drain ? -2 : 0;
    } catch (error) {
        return -1;
    } finally {
        clearTimeout(timer);
        state.wake = null;
        // A capture can be destroyed on another pthread. Release idle realm-local resources.
        state.idle = setTimeout(state.close, 30000);
    }
});

namespace wasm_video_codecs {

enum class Result { Frame, Software, Reseek };

inline void close(unsigned& id) {
    if(id && id != UINT32_MAX)
        wvc_close(id);
    id = 0;
}

// A decoder consumes packets from the caller's demuxer. After any failed
// attempt that moved the cursor, software must restart at a preceding keyframe.
inline Result read(unsigned& id, AVFormatContext* input, int streamIndex, AVPacket* packet,
                   AVFrame* frame, AVRational rate, uint32_t index, bool sequential)
{
    if(id == UINT32_MAX)
        return Result::Software;

    const auto stream = input->streams[streamIndex];
    const auto codec = stream->codecpar;
    const bool hevc = codec->codec_id == AV_CODEC_ID_HEVC;
    const int width = codec->width, height = codec->height;
    if((not hevc && codec->codec_id != AV_CODEC_ID_H264)
       || codec->format != AV_PIX_FMT_YUV420P || width <= 0 || height <= 0
       || width % 2 || height % 2 || rate.num <= 0 || rate.den <= 0
       || not codec->extradata || codec->extradata_size < (hevc ? 23 : 7)
       || codec->extradata[0] != 1 || not input->pb || not (input->pb->seekable & AVIO_SEEKABLE_NORMAL))
        return Result::Software;

    const auto fail = [&](Result result) {
        close(id);
        id = UINT32_MAX;
        return result;
    };
    const int64_t pts = av_rescale_q(index, av_inv_q(rate), stream->time_base);
    if(not id || not sequential || not wvc_present(id)) {
        const bool restarting = id != 0;
        close(id);
        static std::atomic<unsigned> next{1};
        id = next.fetch_add(1, std::memory_order_relaxed);
        if(not wvc_open(id, hevc, width, height, codec->extradata, codec->extradata_size))
            return fail(restarting ? Result::Reseek : Result::Software);
        if(av_seek_frame(input, streamIndex, pts, AVSEEK_FLAG_BACKWARD) < 0)
            return fail(Result::Reseek);
    }

    av_frame_unref(frame);
    const int bytes = av_image_get_buffer_size(AV_PIX_FMT_YUV420P, width, height, 1);
    if(bytes <= 0)
        return fail(Result::Reseek);
    frame->buf[0] = av_buffer_allocz(static_cast<size_t>(bytes) + AV_INPUT_BUFFER_PADDING_SIZE);
    if(not frame->buf[0])
        return fail(Result::Reseek);

    bool drain = false;
    for(;;) {
        // Use the same timestamp-to-frame mapping as FFmpeg's seek loop.
        const int result = wvc_receive(id, width, height, index, drain, frame->buf[0]->data);
        if(result < 0)
            break;
        if(result > 0) {
            const auto format = result == 1 ? AV_PIX_FMT_YUV420P : AV_PIX_FMT_NV12;
            if(av_image_fill_arrays(frame->data, frame->linesize, frame->buf[0]->data,
                                    format, width, height, 1) != bytes)
                break;
            frame->format = format;
            frame->width = width;
            frame->height = height;
            frame->pts = frame->best_effort_timestamp = pts;
            return Result::Frame;
        }

        int status;
        do {
            av_packet_unref(packet);
            status = av_read_frame(input, packet);
        } while(status >= 0 && packet->stream_index != streamIndex);
        if(status == AVERROR_EOF) {
            drain = true;
            continue;
        }
        if(status < 0 || packet->pts == AV_NOPTS_VALUE ||
           av_packet_get_side_data(packet, AV_PKT_DATA_NEW_EXTRADATA, nullptr))
            break;
        const int64_t number = av_rescale_q(packet->pts, stream->time_base, av_inv_q(rate));
        const int sent = wvc_send(id, packet->data, packet->size, packet->flags & AV_PKT_FLAG_KEY, number);
        av_packet_unref(packet);
        if(not sent)
            break;
    }
    av_packet_unref(packet);
    av_frame_unref(frame);
    return fail(Result::Reseek);
}

} // namespace wasm_video_codecs
