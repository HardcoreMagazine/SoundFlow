#include "soundflow-ffmpeg.h"

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/opt.h>
#include <libavutil/channel_layout.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/mathematics.h>
#include <libavutil/intreadwrite.h>
#include <libswresample/swresample.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define IO_BUFFER_SIZE 32768
#define SF_MAX_PLANES 32

// A seek lands a quarter of a second before the wanted frame and the decoder drops the rest.
// MP3 (bit reservoir), Opus and Vorbis (overlap) need that run-up to sound right at the target.
#define SEEK_PREROLL_DIVISOR 4

// Broken packets are skipped, but a stream made of them is not worth decoding.
#define MAX_BAD_PACKETS 200

// Internal Structs

struct SF_Decoder {
    AVFormatContext* format_ctx;
    AVCodecContext* codec_ctx;
    AVPacket* packet;
    AVFrame* frame;
    SwrContext* swr_ctx;       // converts what the codec produces into the sample format the host asked for
    int stream_index;
    AVIOContext* avio_ctx;
    uint8_t* io_buffer;
    sf_read_callback onRead;
    sf_seek_callback onSeek;
    void* pUserData;
    sf_metadata_callback onMetadata;   // optional: told about new tags (radio titles)
    void* pMetadataUserData;
    int target_bytes_per_sample;
    int target_channels;
    int skipping;              // after a seek: drop frames until skip_until_frame
    int64_t skip_until_frame;
    int bad_packets;
    int have_origin;           // origin_ts: timestamp of the first sample we ever hand out (frame index 0)
    int64_t origin_ts;
};

struct SF_Encoder {
    AVFormatContext* format_ctx;
    AVCodecContext* codec_ctx;
    AVStream* stream;
    AVPacket* packet;
    AVFrame* frame;
    AVFrame* temp_frame;
    SwrContext* swr_ctx;
    AVIOContext* avio_ctx;
    uint8_t* io_buffer;
    AVAudioFifo* fifo;
    sf_write_callback onWrite;
    sf_seek_callback onSeek;
    void* pUserData;
    int64_t next_pts;
    SFSampleFormat input_format;
    uint32_t input_sample_rate;
    int finished;
    SF_Result finish_result;
};

// Helper Functions

static enum AVSampleFormat to_ffmpeg_sample_format(SFSampleFormat format) {
    switch (format) {
        case SF_SAMPLE_FORMAT_U8:  return AV_SAMPLE_FMT_U8;
        case SF_SAMPLE_FORMAT_S16: return AV_SAMPLE_FMT_S16;
        // FFmpeg uses 32-bit containers for 24-bit audio, which is fine.
        case SF_SAMPLE_FORMAT_S24: return AV_SAMPLE_FMT_S32;
        case SF_SAMPLE_FORMAT_S32: return AV_SAMPLE_FMT_S32;
        case SF_SAMPLE_FORMAT_F32: return AV_SAMPLE_FMT_FLT;
        default: return AV_SAMPLE_FMT_NONE;
    }
}

static SFSampleFormat from_ffmpeg_sample_format(enum AVSampleFormat format) {
    switch (format) {
        case AV_SAMPLE_FMT_U8:
        case AV_SAMPLE_FMT_U8P:  return SF_SAMPLE_FORMAT_U8;
        case AV_SAMPLE_FMT_S16:
        case AV_SAMPLE_FMT_S16P: return SF_SAMPLE_FORMAT_S16;
        case AV_SAMPLE_FMT_S32:
        case AV_SAMPLE_FMT_S32P: return SF_SAMPLE_FORMAT_S32;
        case AV_SAMPLE_FMT_FLT:
        case AV_SAMPLE_FMT_FLTP: return SF_SAMPLE_FORMAT_F32;
        // FFmpeg does not support a native packed 24-bit format.
        default: return SF_SAMPLE_FORMAT_UNKNOWN;
    }
}

// Tags as "key=value" lines. Line breaks inside a value would break the format, so they become spaces.
static char* tags_to_text(AVDictionary* const* dicts, int count, size_t* out_len) {
    size_t cap = 512, len = 0;
    char* buf = (char*)malloc(cap);
    if (!buf) return NULL;

    for (int i = 0; i < count; i++) {
        const AVDictionaryEntry* entry = NULL;
        while (dicts[i] && (entry = av_dict_iterate(dicts[i], entry))) {
            size_t key_len = strlen(entry->key);
            size_t need = key_len + strlen(entry->value) + 2; // '=' and '\n'
            if (len + need + 1 > cap) {
                while (len + need + 1 > cap) cap *= 2;
                char* grown = (char*)realloc(buf, cap);
                if (!grown) { free(buf); return NULL; }
                buf = grown;
            }
            memcpy(buf + len, entry->key, key_len);
            len += key_len;
            buf[len++] = '=';
            for (const char* p = entry->value; *p; p++) {
                buf[len++] = (*p == '\n' || *p == '\r') ? ' ' : *p;
            }
            buf[len++] = '\n';
        }
    }
    buf[len] = 0;
    if (out_len) *out_len = len;
    return buf;
}

static void emit_tags(SF_Decoder* decoder, AVDictionary* const* dicts, int count) {
    char* text = tags_to_text(dicts, count, NULL);
    if (!text) return;
    decoder->onMetadata(decoder->pMetadataUserData, text);
    free(text);
}

// Frame index <-> stream timestamp. The first sample we hand out is index 0, whatever the container calls its
// start time: Opus in Matroska starts a few ms early (codec delay), MP4 has priming packets before time 0.
static int64_t stream_start_ts(const AVStream* stream) {
    return stream->start_time != AV_NOPTS_VALUE ? stream->start_time : 0;
}

static int64_t origin_of(const SF_Decoder* decoder) {
    return decoder->have_origin ? decoder->origin_ts
                                : stream_start_ts(decoder->format_ctx->streams[decoder->stream_index]);
}

static int64_t ts_to_frame(const SF_Decoder* decoder, int64_t ts) {
    const AVStream* stream = decoder->format_ctx->streams[decoder->stream_index];
    return av_rescale_q(ts - origin_of(decoder), stream->time_base,
                        (AVRational){1, decoder->codec_ctx->sample_rate});
}

static int64_t frame_to_ts(const SF_Decoder* decoder, int64_t frame) {
    const AVStream* stream = decoder->format_ctx->streams[decoder->stream_index];
    return av_rescale_q(frame, (AVRational){1, decoder->codec_ctx->sample_rate},
                        stream->time_base) + origin_of(decoder);
}

static void set_origin(SF_Decoder* decoder, const AVFrame* frame) {
    decoder->origin_ts = frame->best_effort_timestamp != AV_NOPTS_VALUE
        ? frame->best_effort_timestamp
        : stream_start_ts(decoder->format_ctx->streams[decoder->stream_index]);
    decoder->have_origin = 1;
}

// Seeking before anything was read: decode the first frame only to learn what timestamp it carries.
static void probe_origin(SF_Decoder* decoder) {
    for (int tries = 0; !decoder->have_origin && tries < 1000; tries++) {
        int ret = avcodec_receive_frame(decoder->codec_ctx, decoder->frame);
        if (ret == 0) {
            set_origin(decoder, decoder->frame);
            av_frame_unref(decoder->frame);
            return;
        }
        if (ret != AVERROR(EAGAIN) && ret != AVERROR_INVALIDDATA) return;

        av_packet_unref(decoder->packet);
        if (av_read_frame(decoder->format_ctx, decoder->packet) < 0) return;
        if (decoder->packet->stream_index == decoder->stream_index) {
            avcodec_send_packet(decoder->codec_ctx, decoder->packet);
        }
        av_packet_unref(decoder->packet);
    }
}

// Points into a decoded frame 'skip' samples further, for swr_convert. False if the layout is too wide.
static int shift_planes(const AVFrame* frame, int skip, const uint8_t** out) {
    int channels = frame->ch_layout.nb_channels;
    int planar = av_sample_fmt_is_planar((enum AVSampleFormat)frame->format);
    int planes = planar ? channels : 1;
    if (planes > SF_MAX_PLANES) return 0;

    size_t step = (size_t)av_get_bytes_per_sample((enum AVSampleFormat)frame->format) * (planar ? 1 : channels);
    for (int i = 0; i < planes; i++) {
        out[i] = frame->extended_data[i] + (size_t)skip * step;
    }
    return 1;
}

// I/O Callbacks

static int read_packet_callback(void* opaque, uint8_t* buf, int buf_size) {
    SF_Decoder* decoder = (SF_Decoder*)opaque;
    size_t bytes_read = decoder->onRead(decoder->pUserData, buf, buf_size);
    if (bytes_read == 0) {
        return AVERROR_EOF;
    }
    return (int)bytes_read;
}

static int64_t seek_callback_wrapper(void* opaque, int64_t offset, int whence) {
    SF_Decoder* decoder = (SF_Decoder*)opaque;
    // AVSEEK_SIZE is a special request to get the file size.
    if (whence & AVSEEK_SIZE) {
        return -1;
    }
    // FFmpeg sometimes sets one more flag bit in whence (AVSEEK_FORCE: "seek even if it is slow").
    // The host only understands the three plain values, so the flag is cleared before passing it on.
    return decoder->onSeek(decoder->pUserData, offset, whence & ~AVSEEK_FORCE);
}

static int write_packet_callback(void* opaque, const uint8_t* buf, int buf_size) {
    SF_Encoder* encoder = (SF_Encoder*)opaque;
    size_t bytes_written = encoder->onWrite(encoder->pUserData, (void*)buf, buf_size);
    if (bytes_written < buf_size) {
        // Signal an I/O error to FFmpeg if the write was incomplete.
        return AVERROR(EIO);
    }
    return (int)bytes_written;
}

static int64_t encoder_seek_callback(void* opaque, int64_t offset, int whence) {
    SF_Encoder* encoder = (SF_Encoder*)opaque;
    if (whence & AVSEEK_SIZE) {
        return -1;
    }
    // Same as in the decoder's seek callback.
    return encoder->onSeek(encoder->pUserData, offset, whence & ~AVSEEK_FORCE);
}


//  Decoder Implementation

SF_FFMPEG_API SF_Decoder* sf_decoder_create() {
    return (SF_Decoder*)calloc(1, sizeof(SF_Decoder));
}

// Opens the input through the host's callbacks, picks the first audio stream and sets up the converter to
// target_format. Pass no seek callback for a live stream (radio).
SF_FFMPEG_API SF_Result sf_decoder_init(SF_Decoder* decoder, sf_read_callback onRead, sf_seek_callback onSeek, void* pUserData,
                                        SFSampleFormat target_format, SFSampleFormat* out_native_format,
                                        uint32_t* out_channels, uint32_t* out_samplerate) {
    if (!decoder) return SF_RESULT_ERROR_INVALID_ARGS;

    // Set FFmpeg to only log errors
    av_log_set_level(AV_LOG_ERROR);

    decoder->onRead = onRead;
    decoder->onSeek = onSeek;
    decoder->pUserData = pUserData;

    decoder->format_ctx = avformat_alloc_context();
    if (!decoder->format_ctx) return SF_RESULT_ERROR_ALLOCATION_FAILED;
    decoder->io_buffer = (uint8_t*)av_malloc(IO_BUFFER_SIZE);
    if (!decoder->io_buffer) { avformat_free_context(decoder->format_ctx); return SF_RESULT_ERROR_ALLOCATION_FAILED; }

    // Without a seek callback FFmpeg treats the input as a live stream and never tries to seek.
    decoder->avio_ctx = avio_alloc_context(decoder->io_buffer, IO_BUFFER_SIZE, 0, decoder, read_packet_callback, NULL,
                                           onSeek ? seek_callback_wrapper : NULL);
    if (!decoder->avio_ctx) { av_free(decoder->io_buffer); avformat_free_context(decoder->format_ctx); return SF_RESULT_ERROR_ALLOCATION_FAILED; }
    decoder->format_ctx->pb = decoder->avio_ctx;

    // Options for opening the input: no combining of all PMTs of a transport stream, and at most 5 MB and 10 seconds are probed to find the streams
    AVDictionary* options = NULL;
    av_dict_set(&options, "scan_all_pmts", "0", 0);
    av_dict_set(&options, "probesize", "5000000", 0);
    av_dict_set(&options, "analyzeduration", "10000000", 0);

    if (avformat_open_input(&decoder->format_ctx, NULL, NULL, &options) != 0) return SF_RESULT_DECODER_ERROR_OPEN_INPUT;
    if (avformat_find_stream_info(decoder->format_ctx, NULL) < 0) return SF_RESULT_DECODER_ERROR_FIND_STREAM_INFO;

    decoder->stream_index = av_find_best_stream(decoder->format_ctx, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
    if (decoder->stream_index < 0) return SF_RESULT_DECODER_ERROR_NO_AUDIO_STREAM;

    // Ignore all non-audio streams
    for (unsigned int i = 0; i < decoder->format_ctx->nb_streams; i++) {
        if (i != decoder->stream_index) {
            decoder->format_ctx->streams[i]->discard = AVDISCARD_ALL;
        }
    }

    AVStream* stream = decoder->format_ctx->streams[decoder->stream_index];
    const AVCodec* codec = avcodec_find_decoder(stream->codecpar->codec_id);
    if (!codec) return SF_RESULT_DECODER_ERROR_CODEC_NOT_FOUND;

    decoder->codec_ctx = avcodec_alloc_context3(codec);
    if (!decoder->codec_ctx) return SF_RESULT_DECODER_ERROR_CODEC_CONTEXT_ALLOC;

    avcodec_parameters_to_context(decoder->codec_ctx, stream->codecpar);
    // Without this the decoded frames carry timestamps in an unknown unit, and seeking cannot be exact.
    decoder->codec_ctx->pkt_timebase = stream->time_base;
    if (avcodec_open2(decoder->codec_ctx, codec, NULL) < 0) return SF_RESULT_DECODER_ERROR_CODEC_OPEN_FAILED;

    *out_channels = decoder->codec_ctx->ch_layout.nb_channels;
    *out_samplerate = decoder->codec_ctx->sample_rate;
    *out_native_format = from_ffmpeg_sample_format(decoder->codec_ctx->sample_fmt);

    enum AVSampleFormat target_av_format = to_ffmpeg_sample_format(target_format);
    if (target_av_format == AV_SAMPLE_FMT_NONE) return SF_RESULT_DECODER_ERROR_INVALID_TARGET_FORMAT;

    decoder->target_bytes_per_sample = av_get_bytes_per_sample(target_av_format);
    decoder->target_channels = decoder->codec_ctx->ch_layout.nb_channels;

    // Setup resampler to convert from native format to the requested target format
    swr_alloc_set_opts2(&decoder->swr_ctx,
                        &decoder->codec_ctx->ch_layout, target_av_format, decoder->codec_ctx->sample_rate,
                        &decoder->codec_ctx->ch_layout, decoder->codec_ctx->sample_fmt, decoder->codec_ctx->sample_rate,
                        0, NULL);
    if (!decoder->swr_ctx || swr_init(decoder->swr_ctx) < 0) return SF_RESULT_DECODER_ERROR_RESAMPLER_INIT_FAILED;

    decoder->packet = av_packet_alloc();
    decoder->frame = av_frame_alloc();
    if (!decoder->packet || !decoder->frame) return SF_RESULT_DECODER_ERROR_PACKET_FRAME_ALLOC;

    return SF_RESULT_SUCCESS;
}

SF_FFMPEG_API int64_t sf_decoder_get_length_in_pcm_frames(SF_Decoder* decoder) {
    if (!decoder || !decoder->format_ctx || decoder->stream_index < 0) return -1;
    AVStream* stream = decoder->format_ctx->streams[decoder->stream_index];
    if (stream->duration != AV_NOPTS_VALUE) {
        return av_rescale_q(stream->duration, stream->time_base, (AVRational){1, stream->codecpar->sample_rate});
    }
    // Fallback for formats without duration info (e.g. WAV). The container duration is in microseconds.
    if (decoder->format_ctx->duration != AV_NOPTS_VALUE) {
        return av_rescale(decoder->format_ctx->duration, stream->codecpar->sample_rate, AV_TIME_BASE);
    }
    return 0;
}

// FFmpeg says when the length is only a guess from the bitrate (MP3 without a Xing/VBR header, raw AAC).
// Other containers store their length, and adding up packets there can be worse than trusting it.
SF_FFMPEG_API int32_t sf_decoder_length_is_estimated(SF_Decoder* decoder) {
    if (!decoder || !decoder->format_ctx) return 0;
    return decoder->format_ctx->duration_estimation_method == AVFMT_DURATION_FROM_BITRATE ? 1 : 0;
}

// Reads every packet, without decoding, and adds up what they hold. Only for files where the length is estimated.
SF_FFMPEG_API int64_t sf_decoder_scan_length_in_pcm_frames(SF_Decoder* decoder) {
    if (!decoder || !decoder->format_ctx || decoder->stream_index < 0) return -1;
    if (!sf_decoder_length_is_estimated(decoder)) return -1;
    if (!decoder->onSeek || decoder->have_origin || decoder->skipping) return -1;  // needs a way back to the start

    AVStream* stream = decoder->format_ctx->streams[decoder->stream_index];
    const AVRational frames_tb = {1, decoder->codec_ctx->sample_rate};
    int64_t sum = 0;        // in stream time base units
    int64_t head_skip = 0;  // samples the decoder will drop at the start and the end (priming, padding)
    int64_t tail_skip = 0;
    int first = 1;

    while (av_read_frame(decoder->format_ctx, decoder->packet) >= 0) {
        if (decoder->packet->stream_index == decoder->stream_index) {
            int64_t duration = decoder->packet->duration;
            if (duration <= 0 && decoder->codec_ctx->frame_size > 0) {
                duration = av_rescale_q(decoder->codec_ctx->frame_size, frames_tb, stream->time_base);
            }
            sum += duration > 0 ? duration : 0;

            size_t side_size = 0;
            const uint8_t* side = av_packet_get_side_data(decoder->packet, AV_PKT_DATA_SKIP_SAMPLES, &side_size);
            if (side && side_size >= 8) {
                if (first) head_skip = AV_RL32(side);
                tail_skip = AV_RL32(side + 4);  // only the last packet's value is kept
            } else {
                tail_skip = 0;
            }
            first = 0;
        }
        av_packet_unref(decoder->packet);
    }

    // Back to the start, as if nothing had been read.
    avcodec_flush_buffers(decoder->codec_ctx);
    int ret = av_seek_frame(decoder->format_ctx, decoder->stream_index, stream_start_ts(stream), AVSEEK_FLAG_BACKWARD);
    if (ret < 0) ret = av_seek_frame(decoder->format_ctx, -1, 0, AVSEEK_FLAG_BYTE);
    if (ret < 0) return -2;  // read to the end and could not come back: the decoder is no longer usable
    swr_init(decoder->swr_ctx);

    if (head_skip == 0 && decoder->codec_ctx->initial_padding > 0) head_skip = decoder->codec_ctx->initial_padding;
    int64_t total = av_rescale_q(sum, stream->time_base, frames_tb) - head_skip - tail_skip;
    return total > 0 ? total : -1;
}

// Fills the caller's buffer: decode a frame, convert it to the requested format, repeat until the buffer is
// full or the stream ends. Getting fewer frames than asked for means the end was reached.
SF_FFMPEG_API SF_Result sf_decoder_read_pcm_frames(SF_Decoder* decoder, void* pFramesOut, int64_t frameCount, int64_t* out_frames_read) {
    if (!decoder || !pFramesOut || !out_frames_read || frameCount <= 0) return SF_RESULT_ERROR_INVALID_ARGS;

    *out_frames_read = 0;
    uint8_t* out_ptr[] = { (uint8_t*)pFramesOut };
    int64_t frames_read = 0;
    int draining = 0;

    while (frames_read < frameCount) {
        // Check if the resampler has data buffered from previous calls.
        if (swr_get_out_samples(decoder->swr_ctx, 0) > 0) {
            // Call swr_convert with NULL input to flush/read buffered data
            int out_samples = swr_convert(decoder->swr_ctx,
                                         out_ptr,
                                         (int)(frameCount - frames_read),
                                         NULL, 0);

            if (out_samples > 0) {
                out_ptr[0] += out_samples * decoder->target_channels * decoder->target_bytes_per_sample;
                frames_read += out_samples;

                // If we filled the user buffer, we are done for this call.
                if (frames_read >= frameCount) break;
            }
        }

        // Try to receive a decoded frame
        int ret = avcodec_receive_frame(decoder->codec_ctx, decoder->frame);

        if (ret == 0) {
            decoder->bad_packets = 0;
            if (!decoder->have_origin && !decoder->skipping) {
                set_origin(decoder, decoder->frame);
            }

            const uint8_t* const* in_data = (const uint8_t* const*)decoder->frame->extended_data;
            const uint8_t* shifted[SF_MAX_PLANES];
            int in_samples = decoder->frame->nb_samples;

            // Right after a seek: the frames before the wanted one are only the run-up, drop them.
            if (decoder->skipping) {
                int64_t skip = 0;
                int64_t ts = decoder->frame->best_effort_timestamp;
                if (ts != AV_NOPTS_VALUE) {
                    skip = decoder->skip_until_frame - ts_to_frame(decoder, ts);
                }
                if (skip >= in_samples) {
                    av_frame_unref(decoder->frame);
                    continue;
                }
                decoder->skipping = 0;
                if (skip > 0 && shift_planes(decoder->frame, (int)skip, shifted)) {
                    in_data = shifted;
                    in_samples -= (int)skip;
                }
            }

            // Resample the frame to target format
            int out_samples = swr_convert(decoder->swr_ctx,
                                         out_ptr,
                                         (int)(frameCount - frames_read),
                                         in_data,
                                         in_samples);

            if (out_samples > 0) {
                out_ptr[0] += out_samples * decoder->target_channels * decoder->target_bytes_per_sample;
                frames_read += out_samples;
            }
            av_frame_unref(decoder->frame);
            continue;
        }
        else if (ret == AVERROR_EOF) {
            // Drain the resampler completely
            int flushed_samples;
            do {
                flushed_samples = swr_convert(decoder->swr_ctx,
                                             out_ptr,
                                             (int)(frameCount - frames_read),
                                             NULL, 0);
                if (flushed_samples > 0) {
                    out_ptr[0] += flushed_samples * decoder->target_channels * decoder->target_bytes_per_sample;
                    frames_read += flushed_samples;
                }
            } while (flushed_samples > 0 && frames_read < frameCount);

            // End of stream is not an error, break loop and return success.
            break;
        }
        else if (ret == AVERROR_INVALIDDATA) {
            // A damaged frame: skip it and go on with the next packet, like a player should.
            if (++decoder->bad_packets > MAX_BAD_PACKETS) {
                *out_frames_read = frames_read;
                return SF_RESULT_DECODER_ERROR_DECODING_FAILED;
            }
        }
        else if (ret != AVERROR(EAGAIN)) {
            // A unrecoverable decoding error occurred.
            *out_frames_read = frames_read;
            return SF_RESULT_DECODER_ERROR_DECODING_FAILED;
        }

        // If we need more input data (ret == AVERROR(EAGAIN))
        if (draining) {
            // We are draining and still need more data, which means we are done.
            break;
        }

        // Read a new packet from the stream
        av_packet_unref(decoder->packet);
        int read_ret = av_read_frame(decoder->format_ctx, decoder->packet);

        if (read_ret == 0) {
            // Tags that changed in the container (FLAC, AAC, HLS ...).
            if (decoder->onMetadata && (decoder->format_ctx->event_flags & AVFMT_EVENT_FLAG_METADATA_UPDATED)) {
                decoder->format_ctx->event_flags &= ~AVFMT_EVENT_FLAG_METADATA_UPDATED;
                AVDictionary* dicts[2] = { decoder->format_ctx->metadata,
                                           decoder->format_ctx->streams[decoder->stream_index]->metadata };
                emit_tags(decoder, dicts, 2);
            }

            if (decoder->packet->stream_index == decoder->stream_index) {
                // Tags that changed inside the stream: a chained Ogg radio stream starting its next song.
                if (decoder->onMetadata) {
                    size_t size = 0;
                    const uint8_t* update = av_packet_get_side_data(decoder->packet, AV_PKT_DATA_METADATA_UPDATE, &size);
                    if (update && size > 0) {
                        AVDictionary* changed = NULL;
                        if (av_packet_unpack_dictionary(update, size, &changed) >= 0) {
                            emit_tags(decoder, &changed, 1);
                        }
                        av_dict_free(&changed);
                    }
                }

                int send_ret = avcodec_send_packet(decoder->codec_ctx, decoder->packet);
                if (send_ret == AVERROR_INVALIDDATA) {
                    if (++decoder->bad_packets > MAX_BAD_PACKETS) {
                        av_packet_unref(decoder->packet);
                        *out_frames_read = frames_read;
                        return SF_RESULT_DECODER_ERROR_DECODING_FAILED;
                    }
                } else if (send_ret < 0) {
                    av_packet_unref(decoder->packet);
                    *out_frames_read = frames_read;
                    return SF_RESULT_DECODER_ERROR_DECODING_FAILED;
                }
            }
            av_packet_unref(decoder->packet);
        }
        else if (read_ret == AVERROR_EOF) {
            // Reached end of stream, start draining process by sending a NULL packet.
            avcodec_send_packet(decoder->codec_ctx, NULL);
            draining = 1;
        }
        else {
            // A read error occurred.
            *out_frames_read = frames_read;
            return SF_RESULT_DECODER_ERROR_DECODING_FAILED;
        }
    }

    *out_frames_read = frames_read;
    return SF_RESULT_SUCCESS;
}

// Exact seek. A container can only jump to a packet, not to a sample, so we jump a bit before the target
// and the read function throws away the samples in between. Calling this does not read anything yet.
SF_FFMPEG_API SF_Result sf_decoder_seek_to_pcm_frame(SF_Decoder* decoder, int64_t frameIndex) {
    if (!decoder || !decoder->format_ctx || decoder->stream_index < 0 || frameIndex < 0) return SF_RESULT_ERROR_INVALID_ARGS;

    // A live stream has nowhere to seek to.
    if (!decoder->onSeek) return SF_RESULT_DECODER_ERROR_SEEK_FAILED;

    if (!decoder->have_origin) probe_origin(decoder);

    // The run-up may reach before the first sample: MP4 keeps priming packets there that the decoder needs.
    int64_t from = frameIndex - decoder->codec_ctx->sample_rate / SEEK_PREROLL_DIVISOR;

    // Flush buffers and seek
    avcodec_flush_buffers(decoder->codec_ctx);
    int ret = av_seek_frame(decoder->format_ctx, decoder->stream_index, frame_to_ts(decoder, from), AVSEEK_FLAG_BACKWARD);
    if (ret < 0 && from < 0) {
        // Not every demuxer takes a time before the start: use the start itself.
        ret = av_seek_frame(decoder->format_ctx, decoder->stream_index,
                            stream_start_ts(decoder->format_ctx->streams[decoder->stream_index]), AVSEEK_FLAG_BACKWARD);
    }
    if (ret < 0) {
        return SF_RESULT_DECODER_ERROR_SEEK_FAILED;
    }
    swr_init(decoder->swr_ctx);  // Reset resampler state

    // The read function drops the frames before frameIndex, so the next sample read is exactly that one.
    decoder->skip_until_frame = frameIndex;
    decoder->skipping = 1;
    decoder->bad_packets = 0;

    return SF_RESULT_SUCCESS;
}

SF_FFMPEG_API int32_t sf_decoder_get_metadata(SF_Decoder* decoder, char* buffer, int32_t bufferSize) {
    if (!decoder || !decoder->format_ctx || decoder->stream_index < 0) return 0;

    AVDictionary* dicts[2] = { decoder->format_ctx->metadata,
                               decoder->format_ctx->streams[decoder->stream_index]->metadata };
    size_t len = 0;
    char* text = tags_to_text(dicts, 2, &len);
    if (!text) return 0;

    if (buffer && bufferSize > 0) {
        size_t copy = len < (size_t)bufferSize - 1 ? len : (size_t)bufferSize - 1;
        memcpy(buffer, text, copy);
        buffer[copy] = 0;
    }
    free(text);
    return (int32_t)(len + 1);
}

SF_FFMPEG_API void sf_decoder_set_metadata_callback(SF_Decoder* decoder, sf_metadata_callback onMetadata, void* pUserData) {
    if (!decoder) return;
    decoder->onMetadata = onMetadata;
    decoder->pMetadataUserData = pUserData;
}

SF_FFMPEG_API void sf_decoder_free(SF_Decoder* decoder) {
    if (!decoder) return;
    avcodec_free_context(&decoder->codec_ctx);

    // Custom IO context needs special handling for freeing
    if (decoder->format_ctx) {
        if (decoder->format_ctx->pb) {
            av_freep(&decoder->format_ctx->pb->buffer);
            avio_context_free(&decoder->format_ctx->pb);
        }
        avformat_close_input(&decoder->format_ctx);
    }

    av_packet_free(&decoder->packet);
    av_frame_free(&decoder->frame);
    swr_free(&decoder->swr_ctx);
    free(decoder);
}


// Encoder Implementation

SF_FFMPEG_API SF_Encoder* sf_encoder_create() {
    return (SF_Encoder*)calloc(1, sizeof(SF_Encoder));
}

// The formats we write have more than one encoder in FFmpeg: take the real ones (LAME, libvorbis, libopus),
// not the built-in experimental Vorbis and Opus.
static const AVCodec* find_encoder_for(const AVOutputFormat* format) {
    const char* name = NULL;
    switch (format->audio_codec) {
        case AV_CODEC_ID_MP3:    name = "libmp3lame"; break;
        case AV_CODEC_ID_VORBIS: name = "libvorbis"; break;
        case AV_CODEC_ID_OPUS:   name = "libopus"; break;
        default: break;
    }
    const AVCodec* codec = name ? avcodec_find_encoder_by_name(name) : NULL;
    return codec ? codec : avcodec_find_encoder(format->audio_codec);
}

// The first sample format the encoder lists, or the caller's own when it takes anything.
static enum AVSampleFormat pick_sample_format(const AVCodecContext* ctx, const AVCodec* codec, enum AVSampleFormat fallback) {
    const enum AVSampleFormat* formats = NULL;
    int count = 0;
    if (avcodec_get_supported_config(ctx, codec, AV_CODEC_CONFIG_SAMPLE_FORMAT, 0, (const void**)&formats, &count) < 0
        || !formats || count <= 0) {
        return fallback;
    }
    return formats[0];
}

// Opus only takes 8/12/16/24/48 kHz and MP3 stops at 48 kHz. Take the wanted rate when the encoder has it,
// else the next one up, else the highest (the 44.1 kHz family goes to 44.1, so no odd ratios).
static int pick_sample_rate(const AVCodecContext* ctx, const AVCodec* codec, int wanted) {
    const int* rates = NULL;
    int count = 0;
    if (avcodec_get_supported_config(ctx, codec, AV_CODEC_CONFIG_SAMPLE_RATE, 0, (const void**)&rates, &count) < 0
        || !rates || count <= 0) {
        return wanted;
    }

    int next_up = 0, highest = 0, has_44100 = 0;
    for (int i = 0; i < count; i++) {
        if (rates[i] == wanted) return wanted;
        if (rates[i] > highest) highest = rates[i];
        if (rates[i] > wanted && (next_up == 0 || rates[i] < next_up)) next_up = rates[i];
        if (rates[i] == 44100) has_44100 = 1;
    }
    if (next_up) return next_up;
    if (has_44100 && wanted % 44100 == 0) return 44100;
    return highest;
}

// Sends one frame to the encoder (NULL means "flush") and writes every packet that comes out.
static int encode_and_write(SF_Encoder* encoder, AVFrame* frame) {
    int ret = avcodec_send_frame(encoder->codec_ctx, frame);
    if (ret < 0) return ret;

    while (ret >= 0) {
        ret = avcodec_receive_packet(encoder->codec_ctx, encoder->packet);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
            return 0;
        } else if (ret < 0) {
            return ret; // Encoding error
        }
        av_packet_rescale_ts(encoder->packet, encoder->codec_ctx->time_base, encoder->stream->time_base);
        encoder->packet->stream_index = encoder->stream->index;

        // Propagate I/O errors from the write callback.
        int write_ret = av_interleaved_write_frame(encoder->format_ctx, encoder->packet);
        av_packet_unref(encoder->packet);
        if (write_ret < 0) {
            return write_ret; // I/O or muxing error
        }
    }
    return 0;
}

static SF_Result map_encode_error(int ret) {
    return ret == AVERROR(EIO) ? SF_RESULT_ENCODER_ERROR_WRITE_FAILED : SF_RESULT_ENCODER_ERROR_ENCODING_FAILED;
}

// Hands the samples waiting in the FIFO to the encoder in whole frames. With 'final' the short rest goes too.
static SF_Result encode_fifo(SF_Encoder* encoder, int final) {
    // frame_size is 0 for encoders that take any amount (PCM).
    int frame_size = encoder->codec_ctx->frame_size;

    for (;;) {
        int available = av_audio_fifo_size(encoder->fifo);
        if (available <= 0) break;

        int to_read;
        if (frame_size <= 0) to_read = available;
        else if (available >= frame_size) to_read = frame_size;
        else if (final) to_read = available;
        else break;

        // Prepare frame for encoder
        av_frame_unref(encoder->frame);

        encoder->frame->format = encoder->codec_ctx->sample_fmt;
        if (av_channel_layout_copy(&encoder->frame->ch_layout, &encoder->codec_ctx->ch_layout) < 0) {
            return SF_RESULT_ENCODER_ERROR_ENCODING_FAILED;
        }
        encoder->frame->sample_rate = encoder->codec_ctx->sample_rate;
        encoder->frame->nb_samples = to_read;

        int ret = av_frame_get_buffer(encoder->frame, 0);
        if (ret < 0) {
            if (ret == AVERROR(ENOMEM)) return SF_RESULT_ERROR_ALLOCATION_FAILED;
            return SF_RESULT_ENCODER_ERROR_PACKET_FRAME_ALLOC;
        }

        // Read from FIFO
        if (av_audio_fifo_read(encoder->fifo, (void**)encoder->frame->data, to_read) < to_read) {
            return SF_RESULT_ENCODER_ERROR_ENCODING_FAILED;
        }

        // Set PTS
        encoder->frame->pts = encoder->next_pts;
        encoder->next_pts += to_read;

        ret = encode_and_write(encoder, encoder->frame);
        if (ret < 0) return map_encode_error(ret);
    }
    return SF_RESULT_SUCCESS;
}

SF_FFMPEG_API SF_Result sf_encoder_init(SF_Encoder* encoder, const char* format_name, sf_write_callback onWrite, void* pUserData, SFSampleFormat sampleFormat, uint32_t channels, uint32_t sampleRate) {
    return sf_encoder_init_ex(encoder, format_name, NULL, onWrite, NULL, pUserData, sampleFormat, channels, sampleRate);
}

// Starts an encoder for one output file. 'options' sets bitrate, quality or compression level; whatever
// is not set keeps the codec's default. The result goes to the write callback, and the seek callback if
// there is one: WAV, AIFF, FLAC and MP3 go back at the end to put the final length into the file header.
SF_FFMPEG_API SF_Result sf_encoder_init_ex(SF_Encoder* encoder, const char* format_name, const SF_EncoderOptions* options,
                                           sf_write_callback onWrite, sf_seek_callback onSeek, void* pUserData,
                                           SFSampleFormat sampleFormat, uint32_t channels, uint32_t sampleRate) {
    if (!encoder || !format_name || !onWrite) return SF_RESULT_ERROR_INVALID_ARGS;
    if (channels == 0 || sampleRate == 0) return SF_RESULT_ERROR_INVALID_ARGS;

    uint32_t flags = 0;
    if (options) {
        if (options->struct_size < sizeof(SF_EncoderOptions)) return SF_RESULT_ERROR_INVALID_ARGS;
        flags = options->flags;
    }

    // Set FFmpeg to only log errors
    av_log_set_level(AV_LOG_ERROR);

    encoder->onWrite = onWrite;
    encoder->onSeek = onSeek;
    encoder->pUserData = pUserData;
    encoder->next_pts = 0;
    encoder->input_format = sampleFormat;
    encoder->input_sample_rate = sampleRate;

    enum AVSampleFormat input_av_format = to_ffmpeg_sample_format(sampleFormat);
    if (input_av_format == AV_SAMPLE_FMT_NONE) return SF_RESULT_ENCODER_ERROR_INVALID_INPUT_FORMAT;

    const AVOutputFormat* out_fmt = av_guess_format(format_name, NULL, NULL);
    if (!out_fmt) return SF_RESULT_ENCODER_ERROR_FORMAT_NOT_FOUND;

    avformat_alloc_output_context2(&encoder->format_ctx, out_fmt, NULL, NULL);
    if (!encoder->format_ctx) return SF_RESULT_ENCODER_ERROR_FORMAT_NOT_FOUND;

    const AVCodec* codec = find_encoder_for(out_fmt);
    if (!codec) return SF_RESULT_ENCODER_ERROR_CODEC_NOT_FOUND;

    encoder->stream = avformat_new_stream(encoder->format_ctx, codec);
    if (!encoder->stream) return SF_RESULT_ENCODER_ERROR_STREAM_ALLOC;
    encoder->codec_ctx = avcodec_alloc_context3(codec);
    if (!encoder->codec_ctx) return SF_RESULT_ENCODER_ERROR_CODEC_CONTEXT_ALLOC;

    AVChannelLayout ch_layout;
    av_channel_layout_default(&ch_layout, channels);
    // Copy the layout to the context.
    if (av_channel_layout_copy(&encoder->codec_ctx->ch_layout, &ch_layout) < 0) {
        av_channel_layout_uninit(&ch_layout);
        return SF_RESULT_ENCODER_ERROR_CODEC_CONTEXT_ALLOC;
    }
    av_channel_layout_uninit(&ch_layout);

    // The encoder may not take the input rate (Opus, MP3 above 48 kHz): then the samples are resampled below.
    int wanted_rate = ((flags & SF_ENC_SAMPLE_RATE) && options->sample_rate > 0) ? options->sample_rate : (int)sampleRate;
    encoder->codec_ctx->sample_rate = pick_sample_rate(encoder->codec_ctx, codec, wanted_rate);
    encoder->codec_ctx->time_base = (AVRational){1, encoder->codec_ctx->sample_rate};

    // Choose the best sample format the encoder supports
    encoder->codec_ctx->sample_fmt = pick_sample_format(encoder->codec_ctx, codec, input_av_format);

    if (flags & SF_ENC_BIT_RATE) {
        encoder->codec_ctx->bit_rate = options->bit_rate;
    }
    if (flags & SF_ENC_QUALITY) {
        // FFmpeg's way to ask for a quality level instead of a bitrate; libvorbis reads it on the oggenc scale.
        encoder->codec_ctx->flags |= AV_CODEC_FLAG_QSCALE;
        encoder->codec_ctx->global_quality = (int)lrintf(options->quality * FF_QP2LAMBDA);
    }
    if (flags & SF_ENC_COMPRESSION) {
        encoder->codec_ctx->compression_level = options->compression_level;
    }

    if (encoder->format_ctx->oformat->flags & AVFMT_GLOBALHEADER)
        encoder->codec_ctx->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

    if (avcodec_open2(encoder->codec_ctx, codec, NULL) < 0) return SF_RESULT_ENCODER_ERROR_CODEC_OPEN_FAILED;
    if (avcodec_parameters_from_context(encoder->stream->codecpar, encoder->codec_ctx) < 0) return SF_RESULT_ENCODER_ERROR_CONTEXT_PARAMS;

    encoder->io_buffer = (uint8_t*)av_malloc(IO_BUFFER_SIZE);
    if (!encoder->io_buffer) return SF_RESULT_ERROR_ALLOCATION_FAILED;
    encoder->avio_ctx = avio_alloc_context(encoder->io_buffer, IO_BUFFER_SIZE, 1, encoder, NULL, write_packet_callback,
                                           onSeek ? encoder_seek_callback : NULL);
    if (!encoder->avio_ctx) { av_freep(&encoder->io_buffer); return SF_RESULT_ERROR_ALLOCATION_FAILED; }
    encoder->format_ctx->pb = encoder->avio_ctx;

    if (avformat_write_header(encoder->format_ctx, NULL) < 0) return SF_RESULT_ENCODER_ERROR_WRITE_HEADER;

    // Setup resampler to convert from the provided input format to the encoder's required format
    swr_alloc_set_opts2(&encoder->swr_ctx,
                        &encoder->codec_ctx->ch_layout, encoder->codec_ctx->sample_fmt, encoder->codec_ctx->sample_rate,
                        &encoder->codec_ctx->ch_layout, input_av_format, sampleRate, 0, NULL);
    if (!encoder->swr_ctx || swr_init(encoder->swr_ctx) < 0) return SF_RESULT_ENCODER_ERROR_RESAMPLER_INIT_FAILED;

    encoder->packet = av_packet_alloc();
    encoder->frame = av_frame_alloc();
    encoder->temp_frame = av_frame_alloc(); // Allocate reusable temp frame

    encoder->fifo = av_audio_fifo_alloc(encoder->codec_ctx->sample_fmt, encoder->codec_ctx->ch_layout.nb_channels, 1024);

    if (!encoder->packet || !encoder->frame || !encoder->temp_frame || !encoder->fifo) return SF_RESULT_ENCODER_ERROR_PACKET_FRAME_ALLOC;

    return SF_RESULT_SUCCESS;
}

SF_FFMPEG_API SF_Result sf_encoder_write_pcm_frames(SF_Encoder* encoder, void* pFramesIn, int64_t frameCount, int64_t* out_frames_written) {
    if (!encoder || !pFramesIn || !out_frames_written) return SF_RESULT_ERROR_INVALID_ARGS;
    if (encoder->finished) return SF_RESULT_ERROR_INVALID_ARGS;
    if (frameCount <= 0) {
        *out_frames_written = 0;
        return SF_RESULT_SUCCESS;
    }

    *out_frames_written = 0;

    // 1. Resample Input Data
    // Use input_sample_rate to calculate correct delay and output count logic
    int64_t delay = swr_get_delay(encoder->swr_ctx, encoder->input_sample_rate);
    int64_t max_out_samples_64 = av_rescale_rnd(delay + frameCount,
                                                encoder->codec_ctx->sample_rate,
                                                encoder->input_sample_rate,
                                                AV_ROUND_UP);

    if (max_out_samples_64 > INT_MAX || max_out_samples_64 <= 0) {
         return SF_RESULT_ERROR_INVALID_ARGS; // Too many samples
    }
    int max_out_samples = (int)max_out_samples_64;

    // Reset and prepare temp_frame
    av_frame_unref(encoder->temp_frame);

    encoder->temp_frame->format = encoder->codec_ctx->sample_fmt;
    // Copy layout from codec context (deep copy)
    if (av_channel_layout_copy(&encoder->temp_frame->ch_layout, &encoder->codec_ctx->ch_layout) < 0) {
        return SF_RESULT_ENCODER_ERROR_ENCODING_FAILED;
    }

    encoder->temp_frame->sample_rate = encoder->codec_ctx->sample_rate;
    encoder->temp_frame->nb_samples = max_out_samples;

    int ret = av_frame_get_buffer(encoder->temp_frame, 0);
    if (ret < 0) {
        if (ret == AVERROR(ENOMEM)) return SF_RESULT_ERROR_ALLOCATION_FAILED;
        return SF_RESULT_ENCODER_ERROR_RESAMPLER_INIT_FAILED;
    }

    const uint8_t* pIn[] = { (const uint8_t*)pFramesIn };
    int converted_samples = swr_convert(encoder->swr_ctx, encoder->temp_frame->data, encoder->temp_frame->nb_samples, pIn, (int)frameCount);

    if (converted_samples < 0) {
         return SF_RESULT_ENCODER_ERROR_RESAMPLER_INIT_FAILED;
    }

    // 2. Add resampled data to FIFO
    if (av_audio_fifo_realloc(encoder->fifo, av_audio_fifo_size(encoder->fifo) + converted_samples) < 0) {
        return SF_RESULT_ERROR_ALLOCATION_FAILED;
    }

    if (av_audio_fifo_write(encoder->fifo, (void**)encoder->temp_frame->data, converted_samples) < converted_samples) {
        return SF_RESULT_ENCODER_ERROR_ENCODING_FAILED;
    }

    // We can unref temp_frame here to free the large buffer used for resampling
    av_frame_unref(encoder->temp_frame);

    // 3. Encode data from FIFO in fixed-size chunks
    SF_Result result = encode_fifo(encoder, 0);
    if (result != SF_RESULT_SUCCESS) return result;

    *out_frames_written = frameCount;
    return SF_RESULT_SUCCESS;
}

SF_FFMPEG_API SF_Result sf_encoder_finish(SF_Encoder* encoder) {
    if (!encoder) return SF_RESULT_ERROR_INVALID_ARGS;
    if (encoder->finished) return encoder->finish_result;
    encoder->finished = 1;

    // Init did not get as far as the FIFO: there is nothing to write out.
    if (!encoder->fifo) {
        encoder->finish_result = SF_RESULT_ERROR_INVALID_ARGS;
        return encoder->finish_result;
    }

    SF_Result result = SF_RESULT_SUCCESS;

    // 1. A resampler that changed the rate still holds a few samples: they belong to the end of the file.
    int tail = swr_get_out_samples(encoder->swr_ctx, 0);
    if (tail > 0) {
        av_frame_unref(encoder->temp_frame);
        encoder->temp_frame->format = encoder->codec_ctx->sample_fmt;
        if (av_channel_layout_copy(&encoder->temp_frame->ch_layout, &encoder->codec_ctx->ch_layout) >= 0) {
            encoder->temp_frame->sample_rate = encoder->codec_ctx->sample_rate;
            encoder->temp_frame->nb_samples = tail;
            if (av_frame_get_buffer(encoder->temp_frame, 0) >= 0) {
                int flushed = swr_convert(encoder->swr_ctx, encoder->temp_frame->data, tail, NULL, 0);
                if (flushed > 0
                    && av_audio_fifo_realloc(encoder->fifo, av_audio_fifo_size(encoder->fifo) + flushed) >= 0) {
                    av_audio_fifo_write(encoder->fifo, (void**)encoder->temp_frame->data, flushed);
                }
            }
        }
        av_frame_unref(encoder->temp_frame);
    }

    // 2. What is left in the FIFO, including a last frame shorter than the encoder's frame size.
    result = encode_fifo(encoder, 1);

    // 3. Flush the encoder by sending a NULL frame
    if (result == SF_RESULT_SUCCESS) {
        int ret = encode_and_write(encoder, NULL);
        if (ret < 0) result = map_encode_error(ret);
    }

    // 4. The trailer closes the file; a seekable output also gets its header updated here.
    if (av_write_trailer(encoder->format_ctx) < 0 && result == SF_RESULT_SUCCESS) {
        result = SF_RESULT_ENCODER_ERROR_WRITE_FAILED;
    }
    if (encoder->format_ctx->pb) {
        avio_flush(encoder->format_ctx->pb);
        if (encoder->format_ctx->pb->error < 0 && result == SF_RESULT_SUCCESS) {
            result = SF_RESULT_ENCODER_ERROR_WRITE_FAILED;
        }
    }

    encoder->finish_result = result;
    return result;
}

SF_FFMPEG_API void sf_encoder_free(SF_Encoder* encoder) {
    if (!encoder) return;

    // Callers that did not call sf_encoder_finish still get a complete file.
    if (!encoder->finished) {
        sf_encoder_finish(encoder);
    }
    if (encoder->fifo) {
        av_audio_fifo_free(encoder->fifo);
    }

    // Free resources.

    if (encoder->codec_ctx) {
        avcodec_free_context(&encoder->codec_ctx);
    }

    if (encoder->format_ctx) {
        if (encoder->format_ctx->pb) {
            // Flush any buffered data before freeing.
            avio_flush(encoder->format_ctx->pb);
            av_freep(&encoder->format_ctx->pb->buffer);
            avio_context_free(&encoder->format_ctx->pb);
        }
        avformat_free_context(encoder->format_ctx);
    }

    if (encoder->packet) av_packet_free(&encoder->packet);
    if (encoder->frame) av_frame_free(&encoder->frame);
    if (encoder->temp_frame) av_frame_free(&encoder->temp_frame);
    if (encoder->swr_ctx) swr_free(&encoder->swr_ctx);

    free(encoder);
}

// Helper Implementation

SF_FFMPEG_API const char* sf_result_to_string(SF_Result result) {
    switch (result) {
        case SF_RESULT_SUCCESS: return "Success";
        case SF_RESULT_ERROR_INVALID_ARGS: return "Invalid arguments provided";
        case SF_RESULT_ERROR_ALLOCATION_FAILED: return "Memory allocation failed";
        case SF_RESULT_DECODER_ERROR_OPEN_INPUT: return "Failed to open input stream";
        case SF_RESULT_DECODER_ERROR_FIND_STREAM_INFO: return "Failed to find stream information";
        case SF_RESULT_DECODER_ERROR_NO_AUDIO_STREAM: return "No suitable audio stream found";
        case SF_RESULT_DECODER_ERROR_CODEC_NOT_FOUND: return "Audio codec not found";
        case SF_RESULT_DECODER_ERROR_CODEC_CONTEXT_ALLOC: return "Failed to allocate codec context";
        case SF_RESULT_DECODER_ERROR_CODEC_OPEN_FAILED: return "Failed to open codec";
        case SF_RESULT_DECODER_ERROR_INVALID_TARGET_FORMAT: return "Invalid target sample format";
        case SF_RESULT_DECODER_ERROR_RESAMPLER_INIT_FAILED: return "Failed to initialize audio resampler";
        case SF_RESULT_DECODER_ERROR_PACKET_FRAME_ALLOC: return "Failed to allocate packet or frame";
        case SF_RESULT_DECODER_ERROR_SEEK_FAILED: return "Seek operation failed";
        case SF_RESULT_DECODER_ERROR_DECODING_FAILED: return "An unrecoverable error occurred during the decoding process";
        case SF_RESULT_ENCODER_ERROR_FORMAT_NOT_FOUND: return "Output format not found";
        case SF_RESULT_ENCODER_ERROR_CODEC_NOT_FOUND: return "Audio codec for the format not found or not enabled";
        case SF_RESULT_ENCODER_ERROR_STREAM_ALLOC: return "Failed to allocate new audio stream";
        case SF_RESULT_ENCODER_ERROR_CODEC_CONTEXT_ALLOC: return "Failed to allocate encoder codec context";
        case SF_RESULT_ENCODER_ERROR_CODEC_OPEN_FAILED: return "Failed to open encoder codec";
        case SF_RESULT_ENCODER_ERROR_CONTEXT_PARAMS: return "Failed to copy codec parameters to stream";
        case SF_RESULT_ENCODER_ERROR_WRITE_HEADER: return "Failed to write output file header";
        case SF_RESULT_ENCODER_ERROR_INVALID_INPUT_FORMAT: return "Invalid input sample format";
        case SF_RESULT_ENCODER_ERROR_RESAMPLER_INIT_FAILED: return "Failed to initialize audio resampler for encoding";
        case SF_RESULT_ENCODER_ERROR_PACKET_FRAME_ALLOC: return "Failed to allocate packet or frame for encoding";
        case SF_RESULT_ENCODER_ERROR_ENCODING_FAILED: return "An unrecoverable error occurred during the encoding process";
        case SF_RESULT_ENCODER_ERROR_WRITE_FAILED: return "An I/O error occurred while writing the encoded data";
        default: return "Unknown error";
    }
}
