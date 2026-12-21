// LAPSE - Language-Agnostic subtitle synchronization engine
// Copyright (C) 2026 Rasmus Stisen Jensen (rs-jensen)
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program. If not, see <https://www.gnu.org/licenses/>.

#include "decoder.h"
#include "log.h"
#include <chrono>
#include <thread>
#include <atomic>
#include "silero.h"
#include "srt_parser.h"
#include "cuetext.h"
#include <algorithm>
#include <cctype>

static const int RATE = SILERO_RATE;
static const int FRAME_SAMPLES = RATE / 100;
static const int VAD_MODES = 4;
static const double TARGET_LEVEL = 0.05;

static const int LANES = 8;
static const int64_t PRIME_MS = 3000;
static const int64_t PROBE_MS = 180000;

static const int64_t PIECE_MS = 180000;
static const double MIN_GAP_MS = 250;

// 0 is every core, up to 8. A box that transcodes as well wants to keep some
static int wanted_threads = 0;

void set_threads(int n) { wanted_threads = std::max(0, n); }

int worker_threads() {
    if (wanted_threads > 0) return wanted_threads;
    return std::clamp((int)std::thread::hardware_concurrency(), 1, 8);
}

AVFormatContext* open_file(const char* filename) {
        AVFormatContext *pFormatContext = avformat_alloc_context();
    if (!pFormatContext) {
        std::cerr << "ERROR could not allocate memory for Format Context" << '\n';
        return nullptr;
    }

    if (avformat_open_input(&pFormatContext, filename, NULL, NULL) != 0) {
        std::cerr << "ERROR could not open the file" << '\n';
        return nullptr;
    }
    if (avformat_find_stream_info(pFormatContext, NULL) < 0) {
        std::cerr << "ERROR could not get stream info" << '\n';
        avformat_close_input(&pFormatContext);
        return nullptr;
    }

    say() << "Format: " << pFormatContext->iformat->name << " Duration: " << pFormatContext->duration << '\n';
    return pFormatContext;
}

// Plenty of files carry no frame rate worth having, or claim something silly
// like 1000 because they were muxed as variable rate. Time the packets instead
// and take the middle gap, which is the rate whatever plays this will land on
static double measure_fps(AVFormatContext* fmt, int stream) {
    std::vector<int64_t> stamps;
    AVPacket* packet = av_packet_alloc();
    if (!packet) return 0;

    while ((int)stamps.size() < 240 && av_read_frame(fmt, packet) >= 0) {
        if (packet->stream_index == stream && packet->pts != AV_NOPTS_VALUE)
            stamps.push_back(packet->pts);
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    if (stamps.size() < 30) return 0;

    // packets arrive in the order they decode, not the order they are shown
    std::sort(stamps.begin(), stamps.end());
    std::vector<int64_t> gaps;
    for (int i = 1; i < (int)stamps.size(); i++) gaps.push_back(stamps[i] - stamps[i - 1]);
    std::sort(gaps.begin(), gaps.end());

    int64_t middle = gaps[gaps.size() / 2];
    if (middle <= 0) return 0;
    double fps = 1.0 / (middle * av_q2d(fmt->streams[stream]->time_base));

    // mkv counts in whole milliseconds, so 29.97 comes back as 30.303. Land on
    // a rate somebody actually shot at when we are already nearly on one
    static const double rates[] = {23.976, 24, 25, 29.97, 30, 50, 60};
    for (double rate : rates)
        if (std::fabs(fps - rate) < rate * 0.02) return rate;
    return fps;
}

static bool moving_picture(const AVStream* s) {
    return s->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && !(s->disposition & AV_DISPOSITION_ATTACHED_PIC);
}

// MicroDVD subtitles count frames instead of time, so the video has to tell us
// how long a frame lasts. Zero when the file has no video in it
double probe_fps(const char* filename) {
    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, filename, nullptr, nullptr) != 0) return 0;

    double fps = 0;
    if (avformat_find_stream_info(fmt, nullptr) >= 0) {
        int video = -1;
        for (int i = 0; i < (int)fmt->nb_streams; i++) {
            if (moving_picture(fmt->streams[i])) { video = i; break; }
        }

        if (video >= 0) {
            AVRational rate = fmt->streams[video]->avg_frame_rate;
            if (rate.num <= 0 || rate.den <= 0) rate = fmt->streams[video]->r_frame_rate;
            if (rate.num > 0 && rate.den > 0) fps = av_q2d(rate);
            if (fps < 10 || fps > 120) fps = measure_fps(fmt, video);
        }
    }

    avformat_close_input(&fmt);
    return fps;
}

static bool title_has(const AVStream* stream, std::initializer_list<const char*> words) {
    const AVDictionaryEntry* title = av_dict_get(stream->metadata, "title", nullptr, 0);
    if (!title) return false;
    std::string word;
    for (const char* c = title->value;; c++) {
        if (isalpha((unsigned char)*c)) {
            word += (char)tolower((unsigned char)*c);
            continue;
        }
        for (const char* w : words)
            if (word == w) return true;
        if (!*c) return false;
        word.clear();
    }
}

// somebody talking over the film, or describing what is on screen
static bool talks_over(const AVStream* s) {
    return (s->disposition & (AV_DISPOSITION_COMMENT | AV_DISPOSITION_VISUAL_IMPAIRED | AV_DISPOSITION_DESCRIPTIONS))
        || title_has(s, {"commentary"});
}

static int marked_audio_stream(const AVFormatContext* pFormatContext, int wanted) {
    int first = -1;
    int seen = 0;
    for(int i {0}; i < (int)pFormatContext->nb_streams; ++i) {
        if (pFormatContext->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
            if (wanted >= 0) {
                if (seen == wanted) return i;
                seen++;
                continue;
            }
            if (first < 0) first = i;
            if (pFormatContext->streams[i]->disposition & AV_DISPOSITION_DEFAULT) return i;
        }

    }
    if (wanted >= 0) std::cerr << "There is no audio track " << wanted << " in this file\n";
    return first;
}

int find_audio_stream(const AVFormatContext* pFormatContext, int wanted) {
    int marked = marked_audio_stream(pFormatContext, wanted);
    if (wanted >= 0 || marked < 0 || !talks_over(pFormatContext->streams[marked])) return marked;

    int other = -1;
    for (int i = 0; i < (int)pFormatContext->nb_streams; ++i) {
        const AVStream* s = pFormatContext->streams[i];
        if (s->codecpar->codec_type != AVMEDIA_TYPE_AUDIO || talks_over(s)) continue;
        if (!avcodec_find_decoder(s->codecpar->codec_id)) continue;
        if (s->disposition & AV_DISPOSITION_DEFAULT) return i;
        if (other < 0) other = i;
    }
    return other < 0 ? marked : other;
}

// what the cached speech is filed under. a film where the choice moved off a
// commentary must not get what was heard in the commentary back
int audio_cache_track(const AVFormatContext* pFormatContext, int wanted) {
    if (wanted >= 0) return wanted;
    int chosen = find_audio_stream(pFormatContext);
    return chosen == marked_audio_stream(pFormatContext, -1) ? -1 : -2 - chosen;
}

// This is supposed to decode and open the audio from find_audio_stream()
AVCodecContext* open_audio_decoder(const AVFormatContext* pFormatContext, int audio_stream_index) {
    // Casually checking if we can open the decoder ))
    if (audio_stream_index <0) {
        std::cerr << "Error opening the decoder: " << '\n';
        return nullptr;
    }

    // Look for the same codec de decode
    const AVCodec *decoder = avcodec_find_decoder(pFormatContext->streams[audio_stream_index]->codecpar->codec_id);

    if (!decoder) {
        std::cerr << "Necessary decoder not found" << '\n';
        return nullptr;
    }
    AVCodecContext *dec_ctx = avcodec_alloc_context3(decoder);
    if (!dec_ctx) {
        std::cerr << "Failed to allocate decoder context" << '\n';
        return nullptr;
    }
    // This to get value from AVCodecParameters to the AVCodecContext so avcodec_open2 can work with it
    avcodec_parameters_to_context(dec_ctx, pFormatContext->streams[audio_stream_index]->codecpar);
    dec_ctx->thread_count = wanted_threads ? 1 : 0;   // 0 lets ffmpeg take every core, a counted crew gets one each

    int ret = avcodec_open2(dec_ctx, NULL, NULL);
    if (ret < 0) {
        std::cerr << "Cannot open audio decoder" << '\n';
        avcodec_free_context(&dec_ctx);
        return nullptr;
    }
    return dec_ctx;
}

static void keep_only(AVFormatContext* fmt, int stream_index) {
    for (int i = 0; i < (int)fmt->nb_streams; ++i)
        fmt->streams[i]->discard = (i == stream_index) ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
}

static int container_start_ms(const AVFormatContext* fmt) {
    if (fmt->start_time == AV_NOPTS_VALUE) return 0;
    return (int)(fmt->start_time / (AV_TIME_BASE / 1000));
}

static void rewind_file(AVFormatContext* fmt) {
    int64_t start = (fmt->start_time == AV_NOPTS_VALUE) ? 0 : fmt->start_time;
    if (av_seek_frame(fmt, -1, start, AVSEEK_FLAG_BACKWARD) < 0)
        av_seek_frame(fmt, -1, start, AVSEEK_FLAG_BACKWARD | AVSEEK_FLAG_ANY);
}

static bool text_subtitle(AVCodecID id) {
    return id == AV_CODEC_ID_SUBRIP || id == AV_CODEC_ID_ASS || id == AV_CODEC_ID_SSA ||
           id == AV_CODEC_ID_WEBVTT || id == AV_CODEC_ID_MOV_TEXT || id == AV_CODEC_ID_TEXT ||
           id == AV_CODEC_ID_SUBVIEWER || id == AV_CODEC_ID_MICRODVD;
}

static bool bitmap_subtitle(AVCodecID id) {
    return id == AV_CODEC_ID_HDMV_PGS_SUBTITLE || id == AV_CODEC_ID_DVD_SUBTITLE;
}

static std::string packet_text(AVPacket* p, AVCodecID id) {
    std::string s((const char*)p->data, p->size);

    if (id == AV_CODEC_ID_MOV_TEXT) {
        if (s.size() < 2) return "";
        int len = ((unsigned char)s[0] << 8) | (unsigned char)s[1];
        if (len > (int)s.size() - 2) len = (int)s.size() - 2;
        s = s.substr(2, len);
    }

    if (id == AV_CODEC_ID_ASS || id == AV_CODEC_ID_SSA) {
        size_t at = 0;
        int commas = 0;
        while (at < s.size() && commas < 8) {
            if (s[at] == ',') commas++;
            at++;
        }
        if (commas < 8) return "";
        s = s.substr(at);
    }

    bool ass = id == AV_CODEC_ID_ASS || id == AV_CODEC_ID_SSA;
    bool drawing = false;
    std::string out;
    for (size_t i = 0; i < s.size(); i++) {
        size_t close = ass && s[i] == '{' ? s.find('}', i) : std::string::npos;
        if (close != std::string::npos) {
            for (size_t tag = s.find("\\p", i); tag < close; tag = s.find("\\p", tag + 2))
                if (isdigit((unsigned char)s[tag + 2])) drawing = s[tag + 2] != '0';
            i = close;
        }
        else if (s[i] == '\\' && i + 1 < s.size() && (s[i+1] == 'N' || s[i+1] == 'n')) { out += '\n'; i++; }
        else if (s[i] == '|' && id == AV_CODEC_ID_MICRODVD) out += '\n';
        else if (s[i] != '\r' && !drawing) out += s[i];
    }
    size_t first = out.find_first_not_of(" \n");
    if (first == std::string::npos) return "";
    return out.substr(first, out.find_last_not_of(" \n") + 1 - first);
}

static int pgs_objects(const AVPacket* p) {
    for (int at = 0; at + 3 <= p->size; at += 3 + ((p->data[at + 1] << 8) | p->data[at + 2]))
        if (p->data[at] == 0x16) return (at + 13 < p->size) ? p->data[at + 13] : -1;
    return -1;
}

static std::vector<std::pair<int, int>> read_subtitle_stream(AVFormatContext* fmt, int index) {
    std::vector<std::pair<int, int>> spans;
    std::vector<std::pair<int, bool>> marks;
    std::vector<std::string> texts;
    AVPacket* packet = av_packet_alloc();
    if (!packet) return spans;

    keep_only(fmt, index);
    rewind_file(fmt);

    AVRational millis = {1, 1000};
    AVRational tb = fmt->streams[index]->time_base;
    AVCodecID id = fmt->streams[index]->codecpar->codec_id;
    int offset = container_start_ms(fmt);

    while (av_read_frame(fmt, packet) >= 0) {
        if (packet->stream_index == index && packet->pts != AV_NOPTS_VALUE) {
            int start = (int)av_rescale_q(packet->pts, tb, millis) - offset;
            if (start >= 0 && bitmap_subtitle(id)) {
                int shown = (id == AV_CODEC_ID_HDMV_PGS_SUBTITLE) ? pgs_objects(packet) : 1;
                int stop = (id == AV_CODEC_ID_DVD_SUBTITLE) ? spu_stop_ms(packet->data, packet->size) : -1;
                if (shown >= 0) marks.push_back({start, shown > 0});
                if (stop > 0) marks.push_back({start + stop, false});
            } else if (start >= 0 && packet->duration > 0) {
                std::string text = packet_text(packet, id);
                int length = (int)av_rescale_q(packet->duration, tb, millis);
                if (!text.empty() && length > 0 && length < 30000) {
                    spans.push_back({start, start + length});
                    texts.push_back(text);
                }
            }
        }
        av_packet_unref(packet);
    }

    av_packet_free(&packet);

    spans = drop_junk_cues(spans, texts, nullptr);
    std::erase(spans, std::pair<int,int>{0, 0});

    std::sort(marks.begin(), marks.end());
    for (size_t i = 0; i < marks.size(); i++) {
        if (!marks[i].second) continue;
        int end = (i + 1 < marks.size()) ? marks[i + 1].first : marks[i].first + 2000;
        if (end - marks[i].first > 10000) end = marks[i].first + 10000;
        if (end > marks[i].first) spans.push_back({marks[i].first, end});
    }

    std::sort(spans.begin(), spans.end());
    return spans;
}

static bool not_dialogue(const AVStream* s) {
    return title_has(s, {"signs", "songs", "forced", "commentary"});
}

std::vector<std::pair<int, int>> embedded_spans(AVFormatContext* fmt, int wanted) {
    std::vector<int> candidates;
    int seen = 0;

    for (int i = 0; i < (int)fmt->nb_streams; ++i) {
        AVStream* stream = fmt->streams[i];
        if (stream->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE) continue;
        if (!text_subtitle(stream->codecpar->codec_id) && !bitmap_subtitle(stream->codecpar->codec_id)) continue;
        if (wanted >= 0) {
            if (seen++ == wanted) candidates.push_back(i);
            continue;
        }
        if (stream->disposition & AV_DISPOSITION_FORCED) continue;
        if (stream->disposition & AV_DISPOSITION_HEARING_IMPAIRED) continue;
        if (not_dialogue(stream)) continue;
        candidates.push_back(i);
    }

    std::stable_sort(candidates.begin(), candidates.end(), [&](int a, int b) {
        int da = (fmt->streams[a]->disposition & AV_DISPOSITION_DEFAULT) ? 1 : 0;
        int db = (fmt->streams[b]->disposition & AV_DISPOSITION_DEFAULT) ? 1 : 0;
        return da > db;
    });

    for (int index : candidates) {
        std::vector<std::pair<int, int>> spans = read_subtitle_stream(fmt, index);
        if (spans.size() >= 50 || (wanted >= 0 && spans.size() >= MIN_CUES)) {
            say() << "Using embedded subtitle track " << index << " with " << spans.size() << " cues\n";
            return spans;
        }
    }
    return {};
}

static std::vector<int> shot_changes(const std::vector<int>& keys) {
    if (keys.size() < 8) return {};

    std::vector<int> gaps;
    for (size_t i = 1; i < keys.size(); i++) gaps.push_back(keys[i] - keys[i - 1]);
    std::sort(gaps.begin(), gaps.end());

    int middle = gaps[gaps.size() / 2];
    if (middle < 400) return {};

    int even = 0;
    for (int gap : gaps)
        if (std::abs(gap - middle) <= 100) even++;
    if (even * 2 > (int)gaps.size()) return {};

    int longest = gaps.back();
    int capped = 0;
    for (int gap : gaps)
        if (gap >= longest - 80) capped++;
    if (capped < 3) return keys;

    std::vector<int> cuts(1, keys[0]);
    for (size_t i = 1; i < keys.size(); i++)
        if (keys[i] - keys[i - 1] < longest - 80) cuts.push_back(keys[i]);
    return cuts;
}

std::vector<int> picture_cuts(const char* filename) {
    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, filename, nullptr, nullptr) != 0) return {};
    if (avformat_find_stream_info(fmt, nullptr) < 0) {
        avformat_close_input(&fmt);
        return {};
    }

    int video = -1;
    for (int i = 0; i < (int)fmt->nb_streams; i++)
        if (moving_picture(fmt->streams[i])) { video = i; break; }

    if (video < 0) {
        avformat_close_input(&fmt);
        return {};
    }

    for (int i = 0; i < (int)fmt->nb_streams; i++)
        fmt->streams[i]->discard = (i == video) ? AVDISCARD_DEFAULT : AVDISCARD_ALL;

    AVRational millis = {1, 1000};
    AVRational tb = fmt->streams[video]->time_base;
    int offset = container_start_ms(fmt);

    std::vector<int> keys;
    AVPacket* packet = av_packet_alloc();
    while (packet && av_read_frame(fmt, packet) >= 0) {
        if (packet->stream_index == video && (packet->flags & AV_PKT_FLAG_KEY)) {
            int64_t pts = (packet->pts != AV_NOPTS_VALUE) ? packet->pts : packet->dts;
            if (pts != AV_NOPTS_VALUE) {
                int at = (int)av_rescale_q(pts, tb, millis) - offset;
                if (at >= 0) keys.push_back(at);
            }
        }
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    avformat_close_input(&fmt);

    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());

    std::vector<int> cuts = shot_changes(keys);
    say() << "Read " << keys.size() << " keyframes, " << cuts.size() << " of them look like picture cuts\n";
    return cuts;
}

std::vector<int> chapter_marks(const AVFormatContext* fmt) {
    std::vector<int> marks;
    int offset = container_start_ms(fmt);
    for (unsigned i = 0; i < fmt->nb_chapters; i++) {
        int at = (int)av_rescale_q(fmt->chapters[i]->start, fmt->chapters[i]->time_base, AVRational{1, 1000}) - offset;
        if (at > 0) marks.push_back(at);
    }
    std::sort(marks.begin(), marks.end());
    return marks;
}

static std::string stamp(int ms) {
    if (ms < 0) ms = 0;
    char b[32];
    snprintf(b, sizeof(b), "%02d:%02d:%02d,%03d", ms / 3600000, ms / 60000 % 60, ms / 1000 % 60, ms % 1000);
    return b;
}

std::string embedded_text(const char* filename, int wanted) {
    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, filename, nullptr, nullptr) != 0) return "";
    if (avformat_find_stream_info(fmt, nullptr) < 0) { avformat_close_input(&fmt); return ""; }

    int index = -1;
    int seen = 0;
    for (int i = 0; i < (int)fmt->nb_streams; i++) {
        AVStream* s = fmt->streams[i];
        if (s->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE) continue;
        if (!text_subtitle(s->codecpar->codec_id) && !bitmap_subtitle(s->codecpar->codec_id)) continue;
        if (wanted >= 0) {
            if (seen++ == wanted) { index = i; break; }
            continue;
        }
        if (!text_subtitle(s->codecpar->codec_id)) continue;
        if (s->disposition & AV_DISPOSITION_FORCED) continue;
        // the signs of a dubbed release are often the default, take them only when there is nothing else
        auto worth = [&](int at) {
            const AVStream* one = fmt->streams[at];
            return (not_dialogue(one) ? 0 : 2) + ((one->disposition & AV_DISPOSITION_DEFAULT) ? 1 : 0);
        };
        if (index < 0 || worth(i) > worth(index)) index = i;
    }
    if (index < 0 || !text_subtitle(fmt->streams[index]->codecpar->codec_id)) { avformat_close_input(&fmt); return ""; }

    AVCodecID id = fmt->streams[index]->codecpar->codec_id;
    AVRational tb = fmt->streams[index]->time_base;
    AVRational millis = {1, 1000};
    int offset = container_start_ms(fmt);

    keep_only(fmt, index);
    rewind_file(fmt);

    std::vector<std::pair<std::pair<int,int>, std::string>> cues;
    AVPacket* packet = av_packet_alloc();
    if (!packet) { avformat_close_input(&fmt); return ""; }

    while (av_read_frame(fmt, packet) >= 0) {
        if (packet->stream_index == index && packet->pts != AV_NOPTS_VALUE && packet->duration > 0) {
            int start = (int)av_rescale_q(packet->pts, tb, millis) - offset;
            int length = (int)av_rescale_q(packet->duration, tb, millis);
            std::string text = packet_text(packet, id);
            if (start >= 0 && length > 0 && !text.empty())
                cues.push_back({{start, start + length}, text});
        }
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    avformat_close_input(&fmt);

    if (cues.empty()) return "";
    std::sort(cues.begin(), cues.end());
    say() << "Taking subtitle track " << index << " out of the file, " << cues.size() << " cues\n";

    std::string out;
    for (int i = 0; i < (int)cues.size(); i++) {
        out += std::to_string(i + 1) + "\n";
        out += stamp(cues[i].first.first) + " --> " + stamp(cues[i].first.second) + "\n";
        out += cues[i].second + "\n\n";
    }
    return out;
}

static void suppress_music(std::vector<float>& probability, const std::vector<float>& level) {
    int n = (int)level.size();
    if (n < 200) return;

    std::vector<double> sum(n + 1, 0.0);
    std::vector<double> sum_sq(n + 1, 0.0);
    for (int i = 0; i < n; ++i) {
        sum[i + 1] = sum[i] + level[i];
        sum_sq[i + 1] = sum_sq[i] + (double)level[i] * level[i];
    }

    int half = 50;
    for (int i = 0; i < n; ++i) {
        int lo = std::max(0, i - half);
        int hi = std::min(n, i + half + 1);
        int count = hi - lo;

        double mean = (sum[hi] - sum[lo]) / count;
        double var = (sum_sq[hi] - sum_sq[lo]) / count - mean * mean;
        if (var < 0) var = 0;
        if (mean < 1e-6) continue;

        double spread = std::sqrt(var) / mean;
        if (spread < 0.35)
            probability[i] *= (float)(spread / 0.35);
    }
}

static double profile_score(const std::vector<float>& probability) {
    if (probability.size() < 600) return 0.0;

    double total = 0;
    double sure = 0;
    for (float p : probability) {
        total += p;
        sure += std::max(p, 1.0f - p);
    }

    double ratio = total / probability.size();
    double decisive = sure / probability.size();

    double plausible = 1.0;
    if (ratio < 0.15) plausible = ratio / 0.15;
    else if (ratio > 0.65) plausible = std::max(0.0, (1.0 - ratio) / 0.35);

    return decisive * plausible;
}

// how loud it gets when something is happening. the mean is no good, a film
// that is silent most of the time drags it to nothing
static double loud_level(const std::vector<float>& loudness) {
    if (loudness.empty()) return TARGET_LEVEL;
    std::vector<float> rms = loudness;
    size_t at = rms.size() * 9 / 10;
    std::nth_element(rms.begin(), rms.begin() + at, rms.end());
    return rms[at];
}

static std::vector<float> analyse(const std::vector<int16_t>& pcm, bool silero) {
    std::vector<float> probability;
    std::vector<float> loudness;
    loudness.reserve(pcm.size() / FRAME_SAMPLES + 1);

    for (size_t at = 0; at + FRAME_SAMPLES <= pcm.size(); at += FRAME_SAMPLES) {
        double energy = 0;
        for (int i = 0; i < FRAME_SAMPLES; ++i) {
            double v = pcm[at + i] / 32768.0;
            energy += v * v;
        }
        loudness.push_back((float)std::sqrt(energy / FRAME_SAMPLES));
    }
    if (loudness.empty()) return {};

    if (silero) {
        double boost = TARGET_LEVEL * 2.0 / std::max(loud_level(loudness), 1e-5);
        if (boost < 1.0) boost = 1.0;
        if (boost > 12.0) boost = 12.0;

        int total = (int)(pcm.size() / SILERO_WINDOW);
        if (total < 8) return {};

        Lanes run;
        int lanes = (total >= LANES * 64) ? LANES : 1;
        lanes = silero_begin(run, lanes);
        if (!lanes) return {};

        int per = (total + lanes - 1) / lanes;
        std::vector<float> feed((size_t)lanes * SILERO_WINDOW);
        std::vector<float> got(lanes);
        std::vector<float> windows(total, 0.0f);

        for (int step = 0; step < per; ++step) {
            for (int l = 0; l < lanes; ++l) {
                float* row = feed.data() + (size_t)l * SILERO_WINDOW;
                int w = l * per + step;
                if (w >= total) {
                    std::fill(row, row + SILERO_WINDOW, 0.0f);
                    continue;
                }
                const int16_t* src = pcm.data() + (size_t)w * SILERO_WINDOW;
                for (int i = 0; i < SILERO_WINDOW; ++i) {
                    double v = src[i] / 32768.0 * boost;
                    if (v > 1.0) v = 1.0;
                    if (v < -1.0) v = -1.0;
                    row[i] = (float)v;
                }
            }
            if (!silero_step(run, feed.data(), got.data())) return {};
            for (int l = 0; l < lanes; ++l) {
                int w = l * per + step;
                if (w < total) windows[w] = got[l];
            }
        }

        // silero answers once per 32ms, everything else here works in 10ms
        probability.assign(loudness.size(), 0.0f);
        for (size_t i = 0; i < probability.size(); ++i) {
            size_t w = (i * 10 + 5) / 32;
            probability[i] = (w < windows.size()) ? windows[w] : 0.0f;
        }
        return probability;
    }

    Fvad* modes[VAD_MODES] = {nullptr, nullptr, nullptr, nullptr};
    for (int mode = 0; mode < VAD_MODES; ++mode) {
        modes[mode] = fvad_new();
        if (!modes[mode]) {
            for (int m = 0; m < mode; ++m) fvad_free(modes[m]);
            return {};
        }
        fvad_set_mode(modes[mode], mode);
        fvad_set_sample_rate(modes[mode], RATE);
    }

    double level = TARGET_LEVEL;
    size_t frame_no = 0;
    for (size_t at = 0; at + FRAME_SAMPLES <= pcm.size(); at += FRAME_SAMPLES, ++frame_no) {
        level = level * 0.995 + loudness[frame_no] * 0.005;
        double gain = TARGET_LEVEL / std::max(level, 1e-5);
        if (gain > 40.0) gain = 40.0;
        if (gain < 0.5) gain = 0.5;

        int16_t frame[FRAME_SAMPLES];
        for (int i = 0; i < FRAME_SAMPLES; ++i) {
            double v = pcm[at + i] / 32768.0 * gain;
            if (v > 1.0) v = 1.0;
            if (v < -1.0) v = -1.0;
            frame[i] = (int16_t)(v * 32767.0);
        }

        int votes = 0;
        for (int mode = 0; mode < VAD_MODES; ++mode)
            if (fvad_process(modes[mode], frame, FRAME_SAMPLES) == 1) votes++;
        probability.push_back(votes / (float)VAD_MODES);
    }

    for (int mode = 0; mode < VAD_MODES; ++mode)
        if (modes[mode]) fvad_free(modes[mode]);

    suppress_music(probability, loudness);
    return probability;
}


// swr resamples every channel it is handed before it mixes them, so the centre
// or the front pair go in on their own. picked has to outlive the context
static SwrContext* open_mix(const AVCodecContext* dec, int kind, int centre, int left, int right, int* picked) {
    AVChannelLayout mono = AV_CHANNEL_LAYOUT_MONO;
    AVChannelLayout in = dec->ch_layout;
    if (in.nb_channels <= 0) return nullptr;

    int used = (kind == 0) ? 1 : 2;
    picked[0] = (kind == 0) ? centre : left;
    picked[1] = right;
    if (kind != 1) {
        for (int i = 0; i < used; i++)
            if (picked[i] < 0 || picked[i] >= in.nb_channels) return nullptr;
        // only the count, or FFmpeg 5 warns that the layout does not match the channels used
        in.order = AV_CHANNEL_ORDER_UNSPEC;
        in.u.mask = 0;
    }

    SwrContext* swr = nullptr;
    if (swr_alloc_set_opts2(&swr, &mono, AV_SAMPLE_FMT_S16, RATE,
                            &in, dec->sample_fmt, dec->sample_rate, 0, nullptr) < 0)
        return nullptr;

    av_opt_set_int(swr, "filter_size", 16, 0);
    av_opt_set_int(swr, "phase_shift", 8, 0);

    if (kind != 1) {
        AVChannelLayout layout;
        av_channel_layout_default(&layout, used);
        std::vector<double> matrix(in.nb_channels, 0.0);
        for (int i = 0; i < used; i++) matrix[i] = 1.0 / used;

        // uch is what FFmpeg 5 calls uchl
        bool set = av_opt_set_chlayout(swr, "uchl", &layout, 0) >= 0 || av_opt_set_int(swr, "uch", used, 0) >= 0;
        if (!set || swr_set_channel_mapping(swr, picked) < 0 || swr_set_matrix(swr, matrix.data(), in.nb_channels) < 0) {
            swr_free(&swr);
            return nullptr;
        }
    }

    if (swr_init(swr) < 0) {
        swr_free(&swr);
        return nullptr;
    }
    return swr;
}

static void pour(SwrContext* swr, const AVFrame* frame, std::vector<int16_t>& into) {
    if (!swr) return;
    int have = frame ? frame->nb_samples : 0;
    int room = swr_get_out_samples(swr, have);
    if (room <= 0) return;

    size_t at = into.size();
    into.resize(at + room);
    uint8_t* dst = (uint8_t*)(into.data() + at);
    int got = swr_convert(swr, &dst, room, frame ? (const uint8_t**)frame->extended_data : nullptr, have);
    into.resize(at + (got > 0 ? got : 0));
}


static std::vector<int16_t> decode_range(const std::string& path, int stream_index, int mix,
                                         int centre, int left, int right,
                                         int64_t from_ms, int64_t to_ms) {
    std::vector<int16_t> pcm;
    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) != 0) return pcm;
    if (avformat_find_stream_info(fmt, nullptr) < 0) { avformat_close_input(&fmt); return pcm; }
    if (stream_index < 0 || stream_index >= (int)fmt->nb_streams) { avformat_close_input(&fmt); return pcm; }

    AVCodecContext* dec = open_audio_decoder(fmt, stream_index);
    if (!dec) { avformat_close_input(&fmt); return pcm; }

    int picked[2];
    SwrContext* swr = open_mix(dec, mix, centre, left, right, picked);
    if (!swr) { avcodec_free_context(&dec); avformat_close_input(&fmt); return pcm; }

    keep_only(fmt, stream_index);

    AVRational millis = {1, 1000};
    AVRational tb = fmt->streams[stream_index]->time_base;
    int base = container_start_ms(fmt);

    int64_t prime = from_ms > PRIME_MS ? from_ms - PRIME_MS : 0;
    if (from_ms > 0) {
        int64_t target = av_rescale_q(prime + base, millis, tb);
        av_seek_frame(fmt, stream_index, target, AVSEEK_FLAG_BACKWARD);
        avcodec_flush_buffers(dec);
    } else {
        rewind_file(fmt);
    }

    AVPacket* packet = av_packet_alloc();
    AVFrame* frame = av_frame_alloc();
    std::vector<int16_t> scratch;
    bool started = false;
    bool done = false;
    int channels = dec->ch_layout.nb_channels, rate = dec->sample_rate, format = dec->sample_fmt;

    auto drain = [&]() {
        while (!done) {
            int ret = avcodec_receive_frame(dec, frame);
            if (ret < 0) break;

            int64_t pts = frame->best_effort_timestamp;
            double at = (pts == AV_NOPTS_VALUE) ? -1.0
                      : (double)av_rescale_q(pts, tb, millis) - base;

            if (at >= 0 && at >= (double)to_ms) { done = true; av_frame_unref(frame); break; }

            // a TV recording drops from 5.1 to stereo for the adverts, and swr
            // would go on reading channels the frame no longer has
            if (frame->ch_layout.nb_channels != channels || frame->sample_rate != rate || frame->format != format) {
                channels = frame->ch_layout.nb_channels;
                rate = frame->sample_rate;
                format = frame->format;
                swr_free(&swr);
                swr = open_mix(dec, mix, centre, left, right, picked);
                if (!swr) swr = open_mix(dec, 1, -1, -1, -1, picked);
            }

            scratch.clear();
            pour(swr, frame, scratch);

            if (!scratch.empty()) {
                double head = (at >= 0) ? at : (double)from_ms;
                if (!started) {

                    long long skip = (long long)((from_ms - head) * RATE / 1000.0);
                    if (skip <= 0) {
                        pcm.assign((size_t)(-skip), 0);
                        pcm.insert(pcm.end(), scratch.begin(), scratch.end());
                        started = true;
                    } else if (skip < (long long)scratch.size()) {
                        pcm.insert(pcm.end(), scratch.begin() + skip, scratch.end());
                        started = true;
                    }
                } else {
                    double gap = at - (from_ms + pcm.size() * 1000.0 / RATE);
                    if (at >= 0 && gap > MIN_GAP_MS && gap <= PIECE_MS) pcm.resize(pcm.size() + (size_t)(gap * RATE / 1000.0), 0);
                    pcm.insert(pcm.end(), scratch.begin(), scratch.end());
                }
            }
            av_frame_unref(frame);
        }
    };

    while (!done && av_read_frame(fmt, packet) >= 0) {
        if (packet->stream_index == stream_index) {
            if (avcodec_send_packet(dec, packet) >= 0) drain();
        }
        av_packet_unref(packet);
    }
    if (!done) {
        avcodec_send_packet(dec, nullptr);
        drain();
        scratch.clear();
        pour(swr, nullptr, scratch);
        if (started) pcm.insert(pcm.end(), scratch.begin(), scratch.end());
    }

    size_t want = (size_t)((to_ms - from_ms) * RATE / 1000);
    if (pcm.size() > want) pcm.resize(want);

    av_frame_free(&frame);
    av_packet_free(&packet);
    swr_free(&swr);
    avcodec_free_context(&dec);
    avformat_close_input(&fmt);
    return pcm;
}

bool audio_to_wav(const char* path, int stream_index, const std::string& wav) {
    std::vector<int16_t> pcm = decode_range(path, stream_index, 1, -1, -1, -1, 0, MAX_TIME_MS);
    std::ofstream out(wav, std::ios::binary);
    if (pcm.empty() || !out) return false;

    auto put = [&](uint32_t v, int bytes) {
        for (int i = 0; i < bytes; i++) out.put((char)(v >> (8 * i)));
    };
    uint32_t data = (uint32_t)(pcm.size() * 2);
    out.write("RIFF", 4); put(36 + data, 4);
    out.write("WAVEfmt ", 8); put(16, 4); put(1, 2); put(1, 2);
    put(RATE, 4); put(RATE * 2, 4); put(2, 2); put(16, 2);
    out.write("data", 4); put(data, 4);
    out.write((const char*)pcm.data(), data);
    return (bool)out;
}

std::vector<float> speech_profile(AVFormatContext* fmt, AVCodecContext* dec_ctx, int audio_stream_index, int windows, double* coverage) {
    (void)windows;
    bool silero = silero_open();
    if (coverage) *coverage = 1.0;

    int centre = av_channel_layout_index_from_channel(&dec_ctx->ch_layout, AV_CHAN_FRONT_CENTER);
    int left   = av_channel_layout_index_from_channel(&dec_ctx->ch_layout, AV_CHAN_FRONT_LEFT);
    int right  = av_channel_layout_index_from_channel(&dec_ctx->ch_layout, AV_CHAN_FRONT_RIGHT);

    std::vector<int> mixes;
    if (centre >= 0 && dec_ctx->ch_layout.nb_channels > 2) mixes.push_back(0);
    mixes.push_back(1);
    if (left >= 0 && right >= 0 && dec_ctx->ch_layout.nb_channels > 2) mixes.push_back(2);

    std::string path = fmt->url ? fmt->url : "";
    double duration_ms = (fmt->duration != AV_NOPTS_VALUE) ? fmt->duration / 1000.0 : 0.0;


    int winner = mixes[0];
    if (mixes.size() > 1) {
        int64_t probe_at = (int64_t)(duration_ms * 0.35);
        std::vector<double> scores(mixes.size(), 0.0);
        std::vector<std::thread> probes;
        for (size_t m = 0; m < mixes.size(); m++) {
            probes.emplace_back([&, m]() {
                std::vector<int16_t> part = decode_range(path, audio_stream_index, mixes[m], centre, left, right,
                                                         probe_at, probe_at + PROBE_MS);
                std::vector<float> got = analyse(part, silero);
                if (got.empty() && silero) got = analyse(part, false);
                scores[m] = profile_score(got);
            });
            if ((int)probes.size() < worker_threads() && m + 1 < mixes.size()) continue;
            for (auto& t : probes) t.join();
            probes.clear();
        }

        double best = -1;
        for (size_t m = 0; m < mixes.size(); m++) {
            const char* name = (mixes[m] == 0) ? "centre" : (mixes[m] == 2 ? "front pair" : "downmix");
            say() << "Mix " << name << ": score=" << scores[m] << '\n';
            if (scores[m] > best) { best = scores[m]; winner = mixes[m]; }
        }
    }

    int pieces = (int)(((int64_t)duration_ms + PIECE_MS - 1) / PIECE_MS);
    if (pieces < 1) pieces = 1;

    int hands = std::min(worker_threads(), pieces);

    auto ends_at = [&](int j) {
        if (j < pieces - 1) return (j + 1) * PIECE_MS;
        return duration_ms > 0 ? (int64_t)duration_ms + 1000 : (int64_t)MAX_TIME_MS;
    };

    std::vector<std::vector<float>> parts(pieces);
    std::atomic<int> next_piece(0);
    std::atomic<int> finished(0);

    auto worker = [&]() {
        for (;;) {
            int j = next_piece++;
            if (j >= pieces) return;
            std::vector<int16_t> pcm = decode_range(path, audio_stream_index, winner,
                                                    centre, left, right, j * PIECE_MS, ends_at(j));
            parts[j] = analyse(pcm, silero);
            progress("Listening to the audio", ++finished, pieces);
        }
    };

    std::vector<std::thread> crew;
    for (int i = 1; i < hands; ++i) crew.emplace_back(worker);
    worker();
    for (auto& t : crew) t.join();
    progress_done();

    bool empty = false;
    for (auto& p : parts) if (p.empty()) empty = true;
    if (empty && silero) {
        say() << "A piece came back with nothing, running it again on libfvad\n";
        for (int j = 0; j < pieces; ++j) {
            if (!parts[j].empty()) continue;
            parts[j] = analyse(decode_range(path, audio_stream_index, winner, centre, left, right,
                                            j * PIECE_MS, ends_at(j)), false);
        }
    }

    int frames = duration_ms > 0 ? (int)(duration_ms / 10) + 1 : (int)parts[0].size();
    std::vector<float> profile(frames, 0.0f);
    for (int j = 0; j < pieces; ++j) {
        size_t at = (size_t)(j * PIECE_MS / 10);
        for (size_t i = 0; i < parts[j].size(); ++i) {
            size_t k = at + i;
            if (k < profile.size()) profile[k] = parts[j][i];
        }
    }
    return profile;
}
