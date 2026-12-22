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

#include <iostream>
#include <vector>
#include <string>
#include <cstring>
#include <cmath>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <filesystem>
#include <climits>
#include <chrono>
#include <random>
#include <numeric>
#include <optional>
#ifdef _WIN32
    #define WIN32_LEAN_AND_MEAN
    #include <windows.h>
#endif
#include "decoder.h"
#include "silero.h"
#include "srt_parser.h"
#include "cuetext.h"
#include "correlate.h"
#include "align.h"
#include "write_subtitle.h"
#include "log.h"
#include "transcribe.h"

bool is_subtitle(const std::string& path) {
    return !subtitle_kind(path).empty();
}

static bool is_microdvd(const std::string& path) {
    if (subtitle_kind(path) != ".sub") return false;
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) return false;
    std::string text = load_text(path);
    return !is_mpl2(text) && !is_subviewer(text);
}

// Nobody said what rate the frames count in and there is no video to ask. Both
// files cover the same film though, so how long each of them runs for gives it
// away, near enough to tell the handful of rates anyone ever used apart
static double fps_from_length(const std::string& sub_path, const std::string& other_path) {
    static const double rates[] = {23.976, 24, 25, 29.97, 30};

    set_sub_fps(25);        // provisional, it is a ratio so this cancels out
    auto [ours, _o] = process_spans(read_subtitle(sub_path));
    auto [theirs, _t] = process_spans(read_subtitle(other_path));
    set_sub_fps(0);
    if (ours.empty() || theirs.empty()) return 0;

    double we_run = ours.back().second - ours.front().first;
    double they_run = theirs.back().second - theirs.front().first;
    if (we_run <= 0 || they_run <= 0) return 0;

    double got = 25.0 * we_run / they_run;
    double best = 0;
    for (double rate : rates)
        if (best == 0 || std::fabs(rate - got) < std::fabs(best - got)) best = rate;

    if (std::fabs(best - got) > best * 0.08) return 0;
    return best;
}

static int nearest_cut(const std::vector<int>& cuts, int at) {
    auto after = std::lower_bound(cuts.begin(), cuts.end(), at);
    int best = (after != cuts.end()) ? *after : -1;
    if (after != cuts.begin()) {
        int before = *(after - 1);
        if (best < 0 || at - before <= best - at) best = before;
    }
    return best;
}

static int snap_cues(const std::vector<std::pair<int,int>>& cues, const std::vector<int>& cuts,
                     double slope, int window, std::vector<int>& offsets, std::vector<int>& mapping, std::vector<int>& ends) {
    ends.clear();
    if (cues.empty() || cuts.empty() || window <= 0) return 0;

    std::vector<int> per_cue(cues.size(), 0);
    for (size_t i = 0; i < cues.size(); i++) {
        int span = (i < mapping.size()) ? mapping[i] : -1;
        if (span >= 0 && span < (int)offsets.size()) per_cue[i] = offsets[span];
    }

    std::vector<char> touched(cues.size(), 0);
    bool starts_moved = false;
    for (size_t i = 0; i < cues.size(); i++) {
        if (cues[i].second <= cues[i].first) continue;

        int start = (int)std::lround(cues[i].first * (1.0 + slope)) + per_cue[i];
        int end   = (int)std::lround(cues[i].second * (1.0 + slope)) + per_cue[i];

        int cut = nearest_cut(cuts, start);
        if (cut < 0) continue;

        int by = cut - start;
        if (by == 0 || std::abs(by) > window) continue;
        if (start + by < 0 || start + by >= end) continue;

        per_cue[i] += by;
        touched[i] = 1;
        starts_moved = true;
    }

    std::vector<int> begins;
    for (size_t i = 0; i < cues.size(); i++)
        if (cues[i].second > cues[i].first) begins.push_back((int)std::lround(cues[i].first * (1.0 + slope)) + per_cue[i]);
    std::sort(begins.begin(), begins.end());

    ends.assign(cues.size(), 0);
    for (size_t i = 0; i < cues.size(); i++) {
        if (cues[i].second <= cues[i].first) continue;

        int start = (int)std::lround(cues[i].first * (1.0 + slope)) + per_cue[i];
        int end   = (int)std::lround(cues[i].second * (1.0 + slope)) + per_cue[i];

        int cut = nearest_cut(cuts, end);
        if (cut < 0) continue;

        int by = cut - end;
        if (by == 0 || std::abs(by) > window || cut - start < 500) continue;
        auto next = std::lower_bound(begins.begin(), begins.end(), end);
        if (by > 0 && next != begins.end() && *next < cut) continue;

        ends[i] = by;
        touched[i] = 1;
    }

    int moved = (int)std::count(touched.begin(), touched.end(), 1);
    if (moved == 0) ends.clear();

    if (starts_moved) {
        offsets = per_cue;
        mapping.resize(cues.size());
        for (size_t i = 0; i < mapping.size(); i++) mapping[i] = (int)i;
    }
    return moved;
}

static bool number(const char* text, double& into) {
    char* stopped = nullptr;
    double got = std::strtod(text, &stopped);
    if (stopped == text || !stopped || *stopped || !std::isfinite(got)) return false;
    into = got;
    return true;
}

// Listening to a film is the slow part by a mile, so the speech we found gets
// written down. Every other subtitle track for the same film then starts from
// the answer instead of decoding the whole thing again
// a variable set to nothing counts as not set, the way XDG says, or the cache
// lands in whatever folder we were started from
static const char* setting(const char* name) {
    const char* value = std::getenv(name);
    return (value && *value) ? value : nullptr;
}

static std::filesystem::path cache_dir() {
    if (const char* set = setting("LAPSE_CACHE")) return set;
#ifdef _WIN32
    if (const char* local = setting("LOCALAPPDATA")) return std::filesystem::path(local) / "lapse" / "cache";
    if (const char* profile = setting("USERPROFILE")) return std::filesystem::path(profile) / ".cache" / "lapse";
#else
    if (const char* xdg = setting("XDG_CACHE_HOME")) return std::filesystem::path(xdg) / "lapse";
    if (const char* home = setting("HOME")) return std::filesystem::path(home) / ".cache" / "lapse";
#endif
    return std::filesystem::path(".") / ".cache" / "lapse";
}

static std::filesystem::path cache_path(const std::string& video, int track, bool subtitles = false) {
    std::error_code ec;
    uintmax_t size = std::filesystem::file_size(video, ec);
    if (ec) return {};
    auto written = std::filesystem::last_write_time(video, ec);
    if (ec) return {};

    // the same film reached by two names, one relative and one not, is one film
    std::string film = std::filesystem::weakly_canonical(video, ec).string();
    if (ec || film.empty()) film = video;
    std::string key = film + "|" + std::to_string((long long)size) + "|" + std::to_string((long long)written.time_since_epoch().count()) + "|" + std::to_string(track);
    key += subtitles ? "|sub2" : silero_open() ? "|silero" : "|fvad";
    unsigned long long hash = 1469598103934665603ULL;
    for (char c : key) {
        hash ^= (unsigned char)c;
        hash *= 1099511628211ULL;
    }

    std::filesystem::path dir = cache_dir();
    std::filesystem::create_directories(dir, ec);
    if (ec) return {};

    char name[32];
    snprintf(name, sizeof(name), "%016llx.spans", hash);
    return dir / name;
}

static bool load_spans(const std::filesystem::path& path, std::vector<std::pair<int,int>>& spans, std::vector<float>& weights, double& coverage, size_t least = 20) {
    std::ifstream in(path);
    if (!in) return false;

    std::string tag;
    double heard = 0;
    in >> tag >> heard;
    if (tag != "lapse3" || heard < 1.0) return false;
    coverage = heard;

    int start, end;
    float weight;
    while (in >> start >> end >> weight) {
        spans.push_back({start, end});
        weights.push_back(weight);
    }

    if (spans.size() < least) {
        spans.clear();
        weights.clear();
        return false;
    }

    std::error_code ec;
    std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now(), ec);
    return true;
}

static void save_spans(const std::filesystem::path& path, const std::vector<std::pair<int,int>>& spans, const std::vector<float>& weights, double coverage) {
    std::filesystem::path partial = path;
    partial += ".tmp";

    std::ofstream out(partial);
    if (!out) return;

    out << "lapse3 " << coverage << '\n';
    for (int i = 0; i < (int)spans.size(); i++)
        out << spans[i].first << ' ' << spans[i].second << ' ' << (i < (int)weights.size() ? weights[i] : 1.0f) << '\n';

    out.close();
    // a disk that filled up leaves the list cut short, and a short list would
    // be read back as all the speech in the film from then on
    std::error_code ec;
    if (!out) std::filesystem::remove(partial, ec);
    else std::filesystem::rename(partial, path, ec);
}


static std::string temp_file(const std::string& ending) {
    long long now = (long long)std::chrono::steady_clock::now().time_since_epoch().count();
    std::string name = "lapse-" + std::to_string(now) + "-" + std::to_string(std::random_device{}()) + ending;
    return (std::filesystem::temp_directory_path() / name).string();
}

static const double SURE_SIGMA = 8.0;
static std::vector<int> heard_words(const std::string& video, int stream, const std::filesystem::path& cache, const std::string& model) {
    std::filesystem::path saved = cache.empty() ? cache : std::filesystem::path(cache.string() + "." + std::filesystem::path(model).stem().string() + ".words");
    std::vector<int> words;
    std::ifstream in(saved);
    int w;
    while (in >> w) words.push_back(w);
    std::error_code ec;
    if (!words.empty()) {
        std::filesystem::last_write_time(saved, std::filesystem::file_time_type::clock::now(), ec);
        return words;
    }

    std::string wav = temp_file(".wav");
    if (audio_to_wav(video.c_str(), stream, wav)) words = spoken_words(wav, model);
    std::filesystem::remove(wav, ec);

    if (!saved.empty() && !words.empty()) {
        std::ofstream out(saved);
        for (int at : words) out << at << '\n';
        out.close();
        if (!out) std::filesystem::remove(saved, ec);
    }
    return words;
}

static void keep_spoken(std::vector<std::pair<int,int>>& spans, std::vector<float>& weights, const std::vector<int>& words) {
    std::vector<std::pair<int,int>> kept;
    std::vector<float> kept_weights;
    for (size_t i = 0; i < spans.size(); i++) {
        auto heard = std::lower_bound(words.begin(), words.end(), spans[i].first - 300);
        if (heard == words.end() || *heard > spans[i].second + 300) continue;
        kept.push_back(spans[i]);
        if (i < weights.size()) kept_weights.push_back(weights[i]);
    }
    say() << "Whisper heard " << words.size() << " words, " << kept.size() << " of " << spans.size() << " stretches of speech had some\n";
    spans = kept;
    weights = kept_weights;
}

static double sure_sigma = SURE_SIGMA;
static const double SOME_SIGMA = 6.0;
static const int SNAP_WINDOW_MS = 120;

static const int AGREE_MS = 400;


static const int MIN_AGREEING = 3;

enum class Verdict { Solid, Unsure, Nothing };


// A track inside the video can be the wrong thing to line up by, so an answer
// from one that is short of solid gets a second go against the audio
struct Retry {
    bool audio = false;
    std::optional<Verdict> embedded;   // how well the track did, once the audio has been asked for
};
static const int AGAIN = -2;

static bool worth_splitting(const std::vector<int>& offsets, int base, int reach = 60000) {
    int runs = 0;
    size_t i = 0;
    while (i < offsets.size()) {
        size_t j = i;
        while (j + 1 < offsets.size() && offsets[j + 1] == offsets[i]) j++;
        if (j - i + 1 < 12) return false;
        if (std::abs(offsets[i] - base) > reach) return false;
        runs++;
        i = j + 1;
    }
    if (runs < 2) return false;

    int low = offsets[0], high = offsets[0];
    for (int o : offsets) {
        low = std::min(low, o);
        high = std::max(high, o);
    }
    return high - low >= 120;
}

// The refine search only looks a little way around the offset, so a part that
// really sits further out than that gets pressed against the edge of the window
static bool on_the_edge(const std::vector<int>& offsets, int base, int window) {
    for (int o : offsets)
        if (std::abs(o - base) >= window - window / 10) return true;
    return false;
}

static double sigma_after(const std::vector<std::pair<int,int>>& spans, const std::vector<int>& offsets,
                          const std::vector<std::pair<int,int>>& ref_spans, const std::vector<float>& ref_weights, double coverage) {
    std::vector<std::pair<int,int>> moved;
    for (size_t i = 0; i < spans.size(); i++) moved.push_back({spans[i].first + offsets[i], spans[i].second + offsets[i]});
    std::sort(moved.begin(), moved.end());
    return best_offset(moved, ref_spans, ref_weights, coverage).sigma;
}

static bool contradicted(const std::vector<Chunk>& chunks, const std::vector<int>& offsets) {
    for (auto& c : chunks) {
        if (c.sigma < 4.0) continue;
        bool seen = false, close = false;
        for (int o : offsets) {
            seen = seen || std::abs(c.offset - o) <= 2000;
            close = close || std::abs(c.offset - o) <= REFINE_WINDOW_MS;
        }
        if (!seen && (close || c.sigma >= 5.0)) return true;
    }
    return false;
}

static int agree_count(const std::vector<Chunk>& chunks, const std::vector<double>& expected) {
    int agreed = 0;
    for (size_t i = 0; i < chunks.size() && i < expected.size(); i++)
        if (std::abs(chunks[i].offset - expected[i]) <= AGREE_MS) agreed++;
    return agreed;
}

static double agreement_of(const std::vector<Chunk>& chunks, const std::vector<double>& expected) {
    if (chunks.empty()) return 0.0;
    return (double)agree_count(chunks, expected) / chunks.size();
}


static Verdict judge(double sigma, double margin, int agreeing) {
    (void)margin;
    if (sigma < std::min(SOME_SIGMA, sure_sigma)) return Verdict::Nothing;
    if (sigma >= sure_sigma && agreeing >= MIN_AGREEING) return Verdict::Solid;
    return Verdict::Unsure;
}


static int clusters_of(std::vector<Chunk> chunks) {
    std::sort(chunks.begin(), chunks.end(), [](const Chunk& a, const Chunk& b) {
        return a.offset < b.offset;
    });

    int groups = 0;
    size_t i = 0;
    while (i < chunks.size()) {
        size_t j = i;
        while (j + 1 < chunks.size() && chunks[j + 1].offset - chunks[j].offset <= AGREE_MS) j++;
        if (j - i + 1 >= 2) groups++;
        i = j + 1;
    }
    return groups;
}


static bool second_part(const std::vector<Chunk>& chunks, int offset) {
    std::vector<double> away;
    for (auto& c : chunks)
        if (std::abs(c.offset - offset) > REFINE_WINDOW_MS && c.sigma >= SOME_SIGMA) away.push_back(c.offset);
    std::sort(away.begin(), away.end());
    for (size_t i = 1; i < away.size(); i++)
        if (away[i] - away[i - 1] <= AGREE_MS) return true;
    return false;
}

static size_t extension_at(const std::string& path) {
    size_t dot = path.find_last_of('.');
    size_t slash = path.find_last_of("/\\");
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return path.size();
    return dot;
}

static std::string beside(const std::string& path) {
    size_t dot = extension_at(path);
    return path.substr(0, dot) + ".lapse-unsure" + path.substr(dot);
}

static bool restore_backup(const std::string& path) {
    std::string backup = path + ".bak";
    std::error_code ec;
    if (!std::filesystem::exists(backup, ec)) {
        std::cerr << "No backup to restore: " << backup << '\n';
        return false;
    }

    std::filesystem::copy_file(backup, path, std::filesystem::copy_options::overwrite_existing, ec);
    if (ec) {
        std::cerr << "Could not put " << backup << " back: " << ec.message() << '\n';
        return false;
    }
    std::filesystem::remove(backup, ec);
    say() << "Restored " << path << " from the backup\n";
    return true;
}

struct Report {
    std::string mode;
    std::string reference = "vad";
    int offset = 0;
    double ratio = 1.0;
    double confidence = 0;
    double margin = 0;
    double sigma = 0;
    double agreement = 0;
    double coverage = 1.0;
    int cues = 0;
    int ignored = 0;
    int parts = 1;
    int snapped = 0;
    bool written = false;
    bool unchanged = false;
    std::string verdict = "nothing";
    std::string why;
    std::string output;
    std::vector<int> splits;
    std::vector<int> offsets;
};

static bool as_json = false;

static std::string escaped(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == '"' || c == '\\') { out += '\\'; out += c; }
        else if (c == '\n') out += "\\n";
        else if ((unsigned char)c >= 0x20) out += c;
        else {
            char code[8];
            snprintf(code, sizeof(code), "\\u%04x", (unsigned char)c);
            out += code;
        }
    }
    return out;
}

static void report(const Report& r) {
    if (!as_json && r.mode == "shift") {
        say() << "Moved every line by " << r.offset << "ms";
        if (r.ratio != 1.0) say() << " and stretched it by " << r.ratio;
        say() << " -> " << r.output << '\n';
        return;
    }
    if (!as_json) {
        say() << "Done (" << r.mode << "): offset=" << r.offset << "ms";
        if (r.ratio != 1.0) say() << " ratio=" << r.ratio;
        if (r.parts > 1) {
            say() << " parts=" << r.parts << " offsets=";
            for (size_t i = 0; i < r.offsets.size(); i++) say() << (i ? "," : "") << r.offsets[i];
        }
        if (r.snapped) say() << " snapped=" << r.snapped;
        say() << " sigma=" << r.sigma << " agree=" << r.agreement << " confidence=" << r.confidence;
        say() << " [" << r.verdict << "]";
        if (!r.written) say() << " NOT WRITTEN (" << r.why << ")";
        else if (r.unchanged) say() << " -> already in sync, left alone";
        else say() << " -> " << r.output;
        say() << '\n';
        return;
    }

    std::cout << "{\"mode\":\"" << r.mode << "\""
              << ",\"reference\":\"" << r.reference << "\""
              << ",\"offset_ms\":" << r.offset
              << ",\"ratio\":" << std::setprecision(9) << r.ratio << std::setprecision(6)
              << ",\"confidence\":" << r.confidence
              << ",\"margin\":" << r.margin
              << ",\"sigma\":" << r.sigma
              << ",\"agreement\":" << r.agreement
              << ",\"verdict\":\"" << r.verdict << "\""
              << ",\"coverage\":" << r.coverage
              << ",\"cues\":" << r.cues
              << ",\"ignored_cues\":" << r.ignored
              << ",\"parts\":" << r.parts
              << ",\"snapped\":" << r.snapped
              << ",\"written\":" << (r.written ? "true" : "false")
              << ",\"unchanged\":" << (r.unchanged ? "true" : "false");
    if (!r.why.empty()) std::cout << ",\"why\":\"" << escaped(r.why) << "\"";
    std::cout << ",\"output\":\"" << escaped(r.output) << "\"";

    std::cout << ",\"splits\":[";
    for (size_t i = 0; i < r.splits.size(); i++)
        std::cout << (i ? "," : "") << r.splits[i];
    std::cout << "],\"offsets\":[";
    for (size_t i = 0; i < r.offsets.size(); i++)
        std::cout << (i ? "," : "") << r.offsets[i];
    std::cout << "]}\n";
}

void usage() {
    std::cerr << "Usage: lapse <video_or_subtitle> [subtitle] [auto|ols|nosplit|split] [penalty] [--output <path>] [--no-backup] [--no-sidecar] [--no-embedded] [--full-scan] [--no-cache] [--force] [--json] [--quiet] [--dry-run] [--strict] [--confidence N] [--audio-track N] [--sub-track N] [--fps N] [--snap [ms]] [--encoding NAME] [--from video] [--min-shift ms] [--whisper model] [--threads N]\n";
    std::cerr << "       --confidence N   how far the answer has to stand out before the original is overwritten (default " << sure_sigma << ")\n";
    std::cerr << "       --encoding NAME  write the result as utf8, utf8-bom, utf16le, utf16be or latin1 instead of whatever came in\n";
    std::cerr << "       --snap [ms]      pull a cue start onto the picture cut it lands next to, within ms (default " << SNAP_WINDOW_MS << ")\n";
    std::cerr << "       --from video     the subtitle is in sync with this video, move it to the first one by their sound\n";
    std::cerr << "       --min-shift ms   leave the file alone when nothing in it would move by this much\n";
    std::cerr << "       --whisper model  only trust speech whisper-cli hears words in, model is a ggml file like ggml-base.en.bin\n";
    std::cerr << "       --threads N      listen with at most N threads, default every core up to 8\n";
    std::cerr << "       lapse --version\n";
    std::cerr << "       lapse --formats\n";
    std::cerr << "       lapse --vad\n";
    std::cerr << "       lapse --undo <subtitle>\n";
    std::cerr << "       lapse --shift <ms> <subtitle>   move every line by ms, earlier when it is negative\n";
    std::cerr << "       lapse --shift <ms> --ratio R <subtitle>   stretch every time by R first, so a line at t lands at t * R + ms\n";
    std::cerr << "       lapse --batch   read one job per line from stdin, same arguments as above, one json reply per line\n";
}

struct Media {
    AVFormatContext* file = nullptr;
    AVCodecContext* audio = nullptr;
    ~Media() {
        avcodec_free_context(&audio);
        avformat_close_input(&file);
    }
};

static std::vector<std::pair<int,int>> speech_of(const std::string& path, int audio_track, bool use_cache) {
    std::vector<std::pair<int,int>> spans;
    std::vector<float> weights;
    double coverage = 1.0;
    Media media;
    media.file = open_file(path.c_str());
    if (!media.file) return {};

    std::filesystem::path cache = use_cache ? cache_path(path, audio_cache_track(media.file, audio_track)) : std::filesystem::path{};
    if (!cache.empty() && load_spans(cache, spans, weights, coverage)) return spans;

    int stream = find_audio_stream(media.file, audio_track);
    media.audio = open_audio_decoder(media.file, stream);
    if (!media.audio) return {};

    std::tie(spans, weights) = reference_spans(speech_profile(media.file, media.audio, stream, 0, &coverage));
    if (!cache.empty() && !spans.empty()) save_spans(cache, spans, weights, coverage);
    return spans;
}

static std::vector<std::pair<int,int>> embedded_timings(AVFormatContext* file, const std::string& path, int sub_track, bool use_cache) {
    bool any = false;
    for (unsigned i = 0; i < file->nb_streams; i++)
        if (file->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE) any = true;
    if (!any) return {};

    std::vector<std::pair<int,int>> spans;
    std::vector<float> unused;
    double whole = 1.0;
    std::filesystem::path cache = use_cache ? cache_path(path, sub_track, true) : std::filesystem::path{};
    if (!cache.empty() && load_spans(cache, spans, unused, whole, 0)) {
        if (spans.empty()) say() << "The subtitle tracks inside were no use last time, going by the audio\n";
        else say() << "Reusing the subtitle track we read last time (" << spans.size() << " cues)\n";
        return spans;
    }

    spans = embedded_spans(file, sub_track);
    if (!cache.empty()) save_spans(cache, spans, {}, 1.0);
    return spans;
}

static int run(int argc, const char *argv[], Retry& retry) {
    sure_sigma = SURE_SIGMA;
    keep_output_charset();
    set_sub_fps(0);
    set_threads(0);
    end_moves({});

    std::vector<std::string> args;
    std::string output_path;
    bool make_backup = true;
    bool use_embedded = true;
    bool full_scan = false;
    bool use_cache = true;
    bool force = false;
    bool dry_run = false;
    bool strict = false;
    bool no_sidecar = false;
    int audio_track = -1;
    int sub_track = -1;
    int snap_window = 0;
    std::string from_video;
    int min_shift = 1;
    bool recode = false;
    std::string whisper_model;
    double fps = 0;
    double shift_ms = 0;
    double shift_ratio = 1.0;
    bool shifting = false;

    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];
        if (arg == "--json") {
            as_json = true;
            quiet = true;
        } else if (arg == "--quiet") {
            quiet = true;
        } else if (arg == "--dry-run") {
            dry_run = true;
        } else if (arg == "--strict") {
            strict = true;
        } else if (arg == "--audio-track") {
            double got;
            if (i + 1 >= argc || !number(argv[++i], got)) { usage(); return -1; }
            audio_track = (int)got;
        } else if (arg == "--sub-track") {
            double got;
            if (i + 1 >= argc || !number(argv[++i], got)) { usage(); return -1; }
            sub_track = (int)got;
        } else if (arg == "--encoding") {
            Charset how;
            if (i + 1 >= argc || !charset_from_name(argv[++i], &how)) {
                std::cerr << "--encoding wants utf8, utf8-bom, utf16le, utf16be or latin1\n";
                return -1;
            }
            force_output_charset(how);
            recode = true;
        } else if (arg == "--fps") {
            double got;
            if (i + 1 >= argc || !number(argv[++i], got) || got < 10 || got > 120) { usage(); return -1; }
            fps = got;
        } else if (arg == "--confidence") {
            double got;
            if (i + 1 >= argc || !number(argv[++i], got) || got <= 0) {
                std::cerr << "--confidence wants a number above zero\n";
                return -1;
            }
            sure_sigma = got;
        } else if (arg == "--undo") {
            if (i + 1 >= argc) { usage(); return -1; }
            return restore_backup(argv[++i]) ? 0 : 1;
        } else if (arg == "--version") {
            std::cout << LAPSE_VERSION << '\n';
            return 0;
        } else if (arg == "--formats") {
            for (auto& ext : SUBTITLE_FORMATS)
                std::cout << ext << '\n';
            return 0;
        } else if (arg == "--vad") {
            bool silero = silero_open();
            silero_close();
            std::cout << (silero ? "silero\n" : "libfvad\n");
            return silero ? 0 : 1;
        } else if (arg == "--output") {
            if (i + 1 >= argc) { usage(); return -1; }
            output_path = argv[++i];
        } else if (arg == "--no-backup") {
            make_backup = false;
        } else if (arg == "--no-embedded") {
            use_embedded = false;
        } else if (arg == "--full-scan") {
            full_scan = true;
        } else if (arg == "--no-cache") {
            use_cache = false;
        } else if (arg == "--no-sidecar") {
            no_sidecar = true;
        } else if (arg == "--snap") {
            snap_window = SNAP_WINDOW_MS;
            double got;
            if (i + 1 < argc && number(argv[i + 1], got)) {
                if (got < 0 || got > 1000) {
                    std::cerr << "--snap wants a window between 0 and 1000 ms\n";
                    return -1;
                }
                snap_window = (int)got;
                i++;
            }
        } else if (arg == "--from") {
            if (i + 1 >= argc) { usage(); return -1; }
            from_video = argv[++i];
        } else if (arg == "--min-shift") {
            double got;
            if (i + 1 >= argc || !number(argv[++i], got) || got < 0 || got > 60000) {
                std::cerr << "--min-shift wants a number of ms between 0 and 60000\n";
                return -1;
            }
            min_shift = std::max(1, (int)got);
        } else if (arg == "--whisper") {
            if (i + 1 >= argc) { usage(); return -1; }
            whisper_model = argv[++i];
        } else if (arg == "--shift") {
            if (i + 1 >= argc || !number(argv[++i], shift_ms) || std::fabs(shift_ms) > MAX_TIME_MS) {
                std::cerr << "--shift wants a number of ms\n";
                return -1;
            }
            shifting = true;
        } else if (arg == "--threads") {
            double got;
            if (i + 1 >= argc || !number(argv[++i], got) || got < 1 || got > 64) {
                std::cerr << "--threads wants a number from 1 to 64\n";
                return -1;
            }
            set_threads((int)got);
        } else if (arg == "--ratio") {
            if (i + 1 >= argc || !number(argv[++i], shift_ratio) || shift_ratio < 0.5 || shift_ratio > 2.0) {
                std::cerr << "--ratio wants a number between 0.5 and 2\n";
                return -1;
            }
        } else if (arg == "--force") {
            force = true;
        } else {
            args.push_back(arg);
        }
    }

    if (shift_ratio != 1.0 && !shifting) {
        std::cerr << "--ratio goes with --shift\n";
        return -1;
    }

    if (shifting) {
        if (args.size() != 1 || !is_subtitle(args[0])) {
            std::cerr << "--shift wants one subtitle to move\n";
            return -1;
        }
        std::string input_path = args[0];
        if (output_path.empty()) output_path = input_path;
        set_sub_fps(fps);
        if (is_microdvd(input_path) && sub_fps(load_text(input_path)) <= 0) {
            std::cerr << "Cannot tell what frame rate " << input_path << " counts in, pass --fps N\n";
            return 1;
        }

        Report card;
        card.mode = "shift";
        card.reference = "none";
        card.offset = (int)std::lround(shift_ms);
        card.ratio = shift_ratio;
        card.offsets.assign(1, card.offset);
        card.cues = (int)read_subtitle(input_path).size();
        card.verdict = "solid";
        card.written = !dry_run;
        card.unchanged = card.offset == 0 && shift_ratio == 1.0 && output_path == input_path && !recode;
        card.output = output_path;
        if (!dry_run && !card.unchanged) {
            if (make_backup) backup_file(input_path.c_str());
            write_subtitle(input_path, output_path, shift_ratio - 1.0, shift_ms / 1000.0);
        }
        report(card);
        return 0;
    }

    struct Scratch {
        std::string path;
        ~Scratch() {
            std::error_code ec;
            if (!path.empty()) std::filesystem::remove(path, ec);
        }
    } scratch;

    if (args.size() == 1 && !is_subtitle(args[0])) {
        std::string got = embedded_text(args[0].c_str(), sub_track);
        if (got.empty()) {
            std::cerr << "No subtitles inside " << args[0] << " to take out\n";
            return 1;
        }
        std::string put = args[0].substr(0, extension_at(args[0])) + ".lapse.srt";
        if (dry_run) {
            put = temp_file(".srt");
            scratch.path = put;
        }
        std::ofstream file(put, std::ios::binary);
        if (!file) {
            std::cerr << "Cannot write " << put << '\n';
            return 1;
        }
        file << got;
        file.close();
        args.push_back(put);
        use_embedded = false;
        say() << "Wrote " << put << '\n';
    }

    if (args.size() < 2) {
        usage();
        return -1;
    }

    std::string ref_path   = args[0];
    std::string input_path = args[1];
    std::string mode       = (args.size() >= 3) ? args[2] : "auto";
    bool given_penalty     = (args.size() >= 4);

    double typed = 6.0;
    if (given_penalty && !number(args[3].c_str(), typed)) {
        std::cerr << "The penalty has to be a number, not " << args[3] << '\n';
        return -1;
    }
    float p = (float)typed;

    if (mode != "auto" && mode != "ols" && mode != "nosplit" && mode != "split") {
        std::cerr << "Unknown mode: " << mode << ". Use auto, ols, nosplit or split.\n";
        return -1;
    }

    if (!is_subtitle(input_path)) {
        std::cerr << "Unsupported subtitle format: " << input_path << '\n';
        return 1;
    }

    // No --output means carry on overwriting the file we were given
    if (output_path.empty()) output_path = input_path;

    std::vector<std::pair<int,int>> ref_spans;
    std::vector<float> ref_weights;
    double ref_coverage = 1.0;

    // MicroDVD counts frames, not time, so nothing in the file means anything
    // until we know the rate. Ask the video, it is the one the frames get
    // counted against, then whatever the subtitle says about itself. A rate we
    // made up would land every cue in the wrong place, so we stop instead
    bool frames_in = is_microdvd(input_path);
    bool frames_ref = is_microdvd(ref_path);
    if (frames_in || frames_ref) {
        if (fps <= 0 && !is_subtitle(ref_path)) fps = probe_fps(ref_path.c_str());
        set_sub_fps(fps);

        std::string which = frames_in ? input_path : ref_path;
        double used = sub_fps(load_text(which));
        if (used <= 0 && is_subtitle(ref_path)) {
            std::string other = which == ref_path ? input_path : ref_path;
            used = sub_fps(load_text(other));
            if (used <= 0) used = fps_from_length(which, other);
            set_sub_fps(used);
        }
        if (used <= 0) {
            std::cerr << "Cannot tell what frame rate " << which << " counts in. "
                      << "It has no {1}{1} line and there is no video to ask, so pass --fps N\n";
            return 1;
        }
        say() << "MicroDVD frames at " << used << " fps\n";
    }

    std::vector<std::pair<int,int>> timestamps = read_subtitle(input_path);
    std::vector<std::pair<int,int>> cues = timestamps;

    // sounds and [door slams] are in the file but never in the audio. they still get written back out, they just do not get a vote
    int junk = 0;
    timestamps = drop_junk_cues(timestamps, read_cue_text(input_path), &junk);
    if (junk) say() << "Ignoring " << junk << " cues that are not dialogue\n";

    if (!from_video.empty()) {
        if (is_subtitle(ref_path)) {
            std::cerr << "--from wants the video the subtitle is synced to now, and a video to move it to\n";
            return -1;
        }
        timestamps = speech_of(from_video, audio_track, use_cache);
        if (silero_open()) lead_in(timestamps);
        if (timestamps.empty()) {
            std::cerr << "No speech found in: " << from_video << '\n';
            return 1;
        }
        say() << "Lining the speech in " << from_video << " up instead of the cues\n";
    }

    auto [spans, mapping] = process_spans(timestamps, true, mode != "split");
    if (spans.empty()) {
        std::cerr << "No timestamps found in: " << input_path << '\n';
        return 1;
    }

    // Half the scene groups ship an srt containing their own name and nothing
    // else. Four cues will sit on speech at whatever offset you fancy
    if ((int)spans.size() < MIN_CUES && !force) {
        std::cerr << "Only " << spans.size() << " cues in " << input_path
                  << ", that is not enough to go on. Pass --force to sync it anyway.\n";
        if (as_json) {
            Report card;
            card.mode = mode;
            card.reference = "none";
            card.cues = (int)cues.size();
            card.ignored = junk;
            card.output = output_path;
            card.why = "only " + std::to_string(spans.size()) + " cues to line up, not enough to go on";
            report(card);
        }
        return 2;
    }

    // kept around so a thin answer can send us back for the whole film later
    Media media;
    AVFormatContext*& AVC = media.file;
    AVCodecContext*& OAD = media.audio;
    int audio_stream_index = -1;
    std::filesystem::path cache;

    if (is_subtitle(ref_path)) {
        auto [rs, _] = process_spans(drop_junk_cues(read_subtitle(ref_path), read_cue_text(ref_path), nullptr));
        ref_spans = rs;
    } else {
        AVC = open_file(ref_path.c_str());
        if (!AVC) return 1;


        // the audio was no help, so the track we doubted is what there is
        auto back_to_track = [&]() {
            say() << "Nothing to get from the audio, staying with the subtitle track\n";
            retry.audio = false;
            return AGAIN;
        };

        if (use_embedded && !retry.audio) {
            auto [rs, _] = process_spans(embedded_timings(AVC, ref_path, sub_track, use_cache));
            ref_spans = rs;
        }

        cache = use_cache ? cache_path(ref_path, audio_cache_track(AVC, audio_track)) : std::filesystem::path{};
        if (!cache.empty()) say() << "Cache: " << cache.string() << '\n';
        if (ref_spans.empty() && !cache.empty() && load_spans(cache, ref_spans, ref_weights, ref_coverage)) {
            if (full_scan && ref_coverage < 1.0) {
                ref_spans.clear();
                ref_weights.clear();
                ref_coverage = 1.0;
            } else {
                say() << "Reusing the speech we found last time (" << ref_spans.size() << " spans)\n";
            }
        }

        if (ref_spans.empty()) {
            audio_stream_index = find_audio_stream(AVC, audio_track);
            OAD = open_audio_decoder(AVC, audio_stream_index);
            if (!OAD) {
                std::cerr << "No audio track we can decode in: " << ref_path << '\n';
                return retry.audio ? back_to_track() : 1;
            }

            std::vector<float> profile = speech_profile(AVC, OAD, audio_stream_index, full_scan ? 0 : 30, &ref_coverage);
            if (profile.empty()) {
                std::cerr << "Got no audio out of: " << ref_path << '\n';
                return retry.audio ? back_to_track() : 1;
            }

            auto [rs, w] = reference_spans(profile);
            ref_spans = rs;
            ref_weights = w;

            if (!cache.empty()) save_spans(cache, ref_spans, ref_weights, ref_coverage);
        }
    }

    std::vector<int> words;
    if (!whisper_model.empty() && !is_subtitle(ref_path) && !ref_weights.empty()) {
        words = heard_words(ref_path, find_audio_stream(AVC, audio_track), cache, whisper_model);
        if (words.size() < 50) {
            say() << "Whisper heard " << words.size() << " words, too few to go on, using all the speech\n";
            words.clear();
        } else {
            keep_spoken(ref_spans, ref_weights, words);
        }
    }

    if (ref_spans.empty()) {
        std::cerr << "No speech found in: " << ref_path << '\n';
        if (!retry.audio) return 1;
        retry.audio = false;
        return AGAIN;
    }
    say() << "Lining up " << spans.size() << " cues against " << ref_spans.size() << " stretches of speech\n";

    // A split has to pay for itself. How much it has to be worth grows with the size of the file, which is what the 6 was standing in for
    if (!given_penalty) p = (float)std::max(3.0, std::log((double)spans.size()));


    Report card;
    card.coverage = ref_coverage;
    card.cues = (int)cues.size();
    card.ignored = junk;
    card.output = output_path;
    if (is_subtitle(ref_path)) card.reference = "subtitle";
    else if (ref_weights.empty()) card.reference = "embedded";
    else if (!words.empty()) card.reference = "vad+whisper";

    if (!ref_weights.empty() && silero_open()) lead_in(ref_spans);
    align_setup(ref_spans, ref_weights);
    chapter_hints(AVC ? chapter_marks(AVC) : std::vector<int>());
    if (AVC && AVC->nb_chapters > 1) say() << "Reading " << AVC->nb_chapters << " chapters as places the film may have been cut\n";

    std::vector<Chunk> slices = chunk_offsets(spans, ref_spans, ref_weights, 8, ref_coverage);

    // a cache written by a version that only sampled part of the film. listen to the rest of it, it costs seconds now
    if (OAD && ref_coverage < 1.0) {
        say() << "The saved profile only covers part of the film, listening to the rest\n";
        std::vector<float> profile = speech_profile(AVC, OAD, audio_stream_index, 0, &ref_coverage);

        auto [rs2, w2] = reference_spans(profile);
        ref_spans = rs2;
        ref_weights = w2;

        if (!cache.empty()) save_spans(cache, ref_spans, ref_weights, ref_coverage);
        if (!words.empty()) keep_spoken(ref_spans, ref_weights, words);
        if (silero_open()) lead_in(ref_spans);
        align_setup(ref_spans, ref_weights);
        slices = chunk_offsets(spans, ref_spans, ref_weights, 8, ref_coverage);
        card.coverage = ref_coverage;
    }

    //where each slice should have landed if the answer is right
    auto expected_at = [&](int offset, double ratio) {
        std::vector<double> want;
        for (auto& c : slices) want.push_back(c.time * (ratio - 1.0) + offset);
        return want;
    };
    auto expected_from = [&](const std::vector<int>& offsets, const std::vector<std::pair<int,int>>& in, const std::vector<Chunk>& measured) {
        auto middle = [&](int i) { return (in[i].first + in[i].second) / 2.0; };
        std::vector<int> order(in.size());
        std::iota(order.begin(), order.end(), 0);
        std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return middle(a) < middle(b); });

        std::vector<double> want;
        for (auto& c : measured) {
            size_t at = 0;
            while (at + 1 < order.size() && middle(order[at]) < c.time) at++;
            want.push_back(offsets[order[at]]);
        }
        return want;
    };
    auto judge_parts = [&](const std::vector<int>& offsets, const std::vector<std::pair<int,int>>& in, double margin, const std::vector<Chunk>& measured) {
        std::vector<double> want = expected_from(offsets, in, measured);
        card.sigma = sigma_after(in, offsets, ref_spans, ref_weights, ref_coverage);
        card.agreement = agreement_of(measured, want);
        Verdict verdict = judge(card.sigma, margin, agree_count(measured, want));
        // a slice only looks MAX_OFFSET_MS either way, so it says nothing against a piece further out than that
        std::vector<Chunk> able;
        for (size_t i = 0; i < measured.size(); i++)
            if (std::abs(want[i]) <= MAX_OFFSET_MS) able.push_back(measured[i]);
        if (verdict == Verdict::Solid && contradicted(able, offsets)) verdict = Verdict::Unsure;
        return verdict;
    };

    // A piece the refine search pressed against the edge of its window, or one
    // the slices say is somewhere else, gets looked for over the whole range
    auto reach_further = [&](const std::vector<std::pair<int,int>>& in, std::vector<int>& pieces, int base, const std::vector<Chunk>& measured) {
        if (!on_the_edge(pieces, base, REFINE_WINDOW_MS) && !contradicted(measured, pieces)) return;
        std::vector<int> wide = split_alignment(in, ref_spans, ref_weights, p, base);
        if (!worth_splitting(wide, base, SPLIT_WINDOW_MS)) return;
        double narrow = sigma_after(in, pieces, ref_spans, ref_weights, ref_coverage);
        double wider = sigma_after(in, wide, ref_spans, ref_weights, ref_coverage);
        if (wider <= narrow) return;
        say() << "auto: a part sits further out than the refine window reaches, taking the wider search (sigma " << wider << " against " << narrow << ")\n";
        pieces = wide;
    };

    std::vector<int> cuts;
    if (snap_window > 0) {
        if (is_subtitle(ref_path))
            say() << "Nothing to snap to, the reference is a subtitle file\n";
        else
            cuts = picture_cuts(ref_path.c_str());
    }

    // asked before --force has a say, and before anything is written or reported
    auto again = [&](Verdict verdict) {
        if (retry.audio) {
            if (verdict <= *retry.embedded) return false;
            say() << "The audio does worse than the subtitle track, staying with the track\n";
            retry.audio = false;
            return true;
        }
        if (card.reference != "embedded" || sub_track >= 0 || retry.embedded || verdict == Verdict::Solid) return false;
        say() << "The subtitle track inside does not settle it, trying the audio\n";
        retry = {true, verdict};
        return true;
    };

    // solid overwrites, anything short of that goes next to the original
    auto settle = [&](Verdict verdict) {
        if (force) verdict = Verdict::Solid;
        card.verdict = (verdict == Verdict::Solid) ? "solid"
                     : (verdict == Verdict::Unsure) ? "unsure" : "nothing";

        if (verdict == Verdict::Solid) return true;

        const char* because = (verdict == Verdict::Nothing)
            ? "the audio does not back this up, so it is a guess"
            : "not sure enough to touch the original";

        if (strict || no_sidecar) {
            card.why = because;
            return false;
        }
        output_path = beside(output_path);
        make_backup = false;
        card.why = because;
        card.output = output_path;
        return true;
    };

    auto still = [&](const std::vector<int>& offsets, double slope) {
        if (slope != 0.0 || output_path != input_path) return false;
        for (int o : offsets)
            if (std::abs(o) >= min_shift) return false;
        return true;
    };

    auto keep_timing = [&](std::vector<int>& offsets) {
        offsets.assign(offsets.size(), 0);
        card.offset = 0;
        card.offsets.assign(1, 0);
        card.splits.clear();
        card.parts = 1;
        card.unchanged = false;
    };

    auto save = [&](const std::vector<int>& offs, const std::vector<int>& map, Verdict verdict, double slope = 0.0) {
        if (again(verdict)) return AGAIN;
        card.ratio = 1.0 + slope;

        std::vector<int> offsets = offs;
        std::vector<int> mapping = map;
        if (!from_video.empty()) {
            offsets.assign(cues.size(), offs[0]);
            for (size_t i = 0; i < cues.size(); i++) {
                size_t k = std::upper_bound(timestamps.begin(), timestamps.end(), std::make_pair(cues[i].first, INT_MAX)) - timestamps.begin();
                if (k == timestamps.size() || (k > 0 && cues[i].first - timestamps[k - 1].second < timestamps[k].first - cues[i].first)) k--;
                offsets[i] = offs[map[k]];
            }
            mapping.resize(cues.size());
            for (size_t i = 0; i < mapping.size(); i++) mapping[i] = (int)i;
        }

        card.offsets.clear();
        for (size_t i = 0; i < mapping.size(); i++) {
            int at = offsets[mapping[i]];
            if (!card.offsets.empty() && at == card.offsets.back()) continue;
            if (i > 0) card.splits.push_back((int)i);
            card.offsets.push_back(at);
        }
        card.parts = (int)card.splits.size() + 1;

        if (!settle(verdict)) { report(card); return 3; }
        card.written = !dry_run;

        std::vector<int> ends;
        card.snapped = snap_cues(cues, cuts, slope, snap_window, offsets, mapping, ends);
        end_moves(ends);
        card.unchanged = ends.empty() && still(offsets, slope);
        if (card.unchanged && recode) keep_timing(offsets);

        if (!dry_run && !card.unchanged) {
            if (make_backup) backup_file(input_path.c_str());
            write_subtitle(input_path, output_path, slope, 0, offsets, mapping);
        }
        report(card);
        return (verdict != Verdict::Solid && !force) ? 3 : 0;
    };

    auto save_ols = [&](double slope, double intercept, Verdict verdict) {
        if (again(verdict)) return AGAIN;
        card.ratio = 1.0 + slope;
        card.offset = (int)std::lround(intercept * 1000.0);
        card.offsets.assign(1, card.offset);

        if (!settle(verdict)) { report(card); return 3; }
        card.written = !dry_run;

        std::vector<int> offsets(1, (int)std::lround(intercept * 1000.0));
        std::vector<int> mapping(cues.size(), 0);
        std::vector<int> ends;
        card.snapped = snap_cues(cues, cuts, slope, snap_window, offsets, mapping, ends);
        end_moves(ends);
        card.unchanged = ends.empty() && still(offsets, slope);
        if (card.unchanged && recode) {
            keep_timing(offsets);
            intercept = 0;
        }

        if (!dry_run && !card.unchanged) {
            if (make_backup) backup_file(input_path.c_str());
            if (card.snapped) write_subtitle(input_path, output_path, slope, 0, offsets, mapping);
            else write_subtitle(input_path, output_path, slope, intercept);
        }
        report(card);
        return (verdict != Verdict::Solid && !force) ? 3 : 0;
    };

    if (mode == "ols") {
        // Try the framerates people actually ship first. Only when none of them fit do we search the ratios in between, which is the one thing that can still catch a stretch that isnt a standard ratio
        auto [ratio, offset, confidence, sigma] = best_framerate(spans, ref_spans, ref_weights, ref_coverage);
        double slope = ratio - 1.0;
        double intercept = offset / 1000.0;

        if (sigma < SOME_SIGMA) say() << "No framerate fit well, searching the ratios in between\n";
        auto [r, shift, found] = (sigma < SOME_SIGMA) ? search_ratio(spans, ref_spans, ref_weights, ref_coverage, 0.94, 1.06)
                                                       : search_ratio(spans, ref_spans, ref_weights, ref_coverage, ratio - 0.003, ratio + 0.003);
        if (found > sigma + 1.0) {
            slope = r - 1.0;
            intercept = shift / 1000.0;
            sigma = found;
        }

        card.mode = "ols";
        card.confidence = confidence;
        card.margin = 1.0;
        card.sigma = sigma;
        std::vector<Chunk> after = chunk_offsets(stretch(spans, 1.0 + slope), ref_spans, ref_weights, 8, ref_coverage);
        std::vector<double> want(after.size(), intercept * 1000.0);
        card.agreement = agreement_of(after, want);
        return save_ols(slope, intercept, judge(sigma, 1.0, agree_count(after, want)));

    } else if (mode == "nosplit") {
        auto [offset, confidence, margin, sigma] = best_offset(spans, ref_spans, ref_weights, ref_coverage);
        card.mode = "nosplit";
        card.offset = offset;
        card.confidence = confidence;
        card.margin = margin;
        card.sigma = sigma;
        std::vector<double> want = expected_at(offset, 1.0);
        card.agreement = agreement_of(slices, want);
        std::vector<int> offsets(spans.size(), offset);
        return save(offsets, mapping, judge(sigma, margin, agree_count(slices, want)));

    } else if (mode == "split") {
        // Lock onto the whole file first and let the split search work around that it only has to look at the offsets near the one we found
        auto [offset, confidence, margin, sigma] = best_offset(spans, ref_spans, ref_weights, ref_coverage);
        card.mode = "split";
        card.offset = offset;
        card.confidence = confidence;
        card.margin = margin;
        card.sigma = sigma;
        std::vector<int> offsets = split_alignment(spans, ref_spans, ref_weights, p, offset);
        return save(offsets, mapping, judge_parts(offsets, spans, margin, slices));

    } else if (mode == "auto") {
        auto [order_spans, order_mapping] = process_spans(timestamps, true, false);
        std::vector<int> cuts = backward_jumps(order_spans);
        if (!cuts.empty()) {
            say() << "auto: the subtitle restarts " << cuts.size() << " time(s), so this is one file per part\n";

            double worst_sigma = 99.0;
            std::vector<int> joined = offsets_for_cuts(order_spans, ref_spans, ref_weights, cuts, ref_coverage, &worst_sigma);
            joined = split_alignment(order_spans, ref_spans, ref_weights, p, joined[0]);
            card.mode = "auto/restart";
            card.offset = joined.empty() ? 0 : joined[0];
            card.sigma = worst_sigma;
            card.margin = 1.0;
            int backing = (worst_sigma >= 4.0) ? MIN_AGREEING : 0;
            card.agreement = backing ? 1.0 : 0.0;
            return save(joined, order_mapping, judge(worst_sigma, 1.0, backing));
        }

        auto [offset, confidence, margin, sigma] = best_offset(spans, ref_spans, ref_weights, ref_coverage);

        int flat = agree_count(slices, expected_at(offset, 1.0));

        //  or sit on a line instead, which is what a wrong framerate looks like
        auto [drift, start] = robust_line(slices);
        int sloped = 0;
        for (auto& c : slices)
            if (std::abs(c.offset - (drift * c.time + start)) <= AGREE_MS) sloped++;

        int groups = clusters_of(slices);
        say() << "auto: " << flat << " of " << slices.size() << " slices back the offset, "
              << sloped << " sit on a line, " << groups << " group(s)\n";

        // 24 and 23.976 are so close that a file cut into a stair of small jumps
        // fits either, so here too every cut has to pay for itself
        auto nearest_rate = [&](double ratio, double seen, int window_ms, int step_ms) {
            auto fit = [&](double r) {
                std::vector<std::pair<int,int>> scaled = stretch(spans, r);
                int at = best_offset(scaled, ref_spans, ref_weights, ref_coverage).offset;
                std::vector<int> tidied = split_alignment(scaled, ref_spans, ref_weights, p, at, window_ms, step_ms);
                int jumps = 0;
                for (size_t i = 1; i < tidied.size(); i++) jumps += tidied[i] != tidied[i - 1];
                return sigma_after(scaled, tidied, ref_spans, ref_weights, ref_coverage) - jumps;
            };
            double best = fit(ratio);
            for (double r : FRAMERATE_RATIOS) {
                if (r == ratio || std::abs(r - seen) > 0.004) continue;
                double got = fit(r);
                if (got > best) {
                    say() << "auto: " << r << " fits better than " << ratio << " once the file is cut\n";
                    best = got;
                    ratio = r;
                }
            }
            return ratio;
        };

        std::string choice;
        double ratio = 1.0;
        double seen = 0;

        bool drifts = sloped >= MIN_AGREEING + 1 && std::abs(drift) > 1e-5;
        bool distant = second_part(slices, offset);
        auto look_far = [&]() {
            if (!distant)
                distant = second_part(chunk_offsets(spans, ref_spans, ref_weights, 16, ref_coverage, CONCAT_SEARCH_MS), offset);
            return distant;
        };

        if (flat >= MIN_AGREEING && !(drifts && sloped >= flat + 2) && !look_far()) {
            choice = "shifted";
        } else if (drifts && (flat < MIN_AGREEING || sloped >= flat + 2)) {
            // most slices agree on one offset, so a far part explains the slight slope better than a drift
            choice = "drifting";
            seen = 1.0 + drift;
            ratio = snap_ratio(seen);
            auto [searched, unused, searched_sigma] = search_ratio(spans, ref_spans, ref_weights, ref_coverage, 1.0 + drift - 0.003, 1.0 + drift + 0.003);
            if (searched_sigma > best_offset(stretch(spans, ratio), ref_spans, ref_weights, ref_coverage).sigma + 1.0) ratio = searched;
        } else if (groups >= 2 || distant) {
            choice = "recut";
        } else {

            say() << "auto: nothing agreed, trying the framerates\n";
            auto [r, shift, conf2, sigma2] = best_framerate(spans, ref_spans, ref_weights, ref_coverage);


            if (r != 1.0 && sigma2 >= sure_sigma && sigma2 > sigma + 2.0) {
                choice = "drifting";
                ratio = seen = r;
            } else if (double by_slice = slice_framerate(spans, ref_spans, ref_weights, ref_coverage); by_slice != 1.0) {
                by_slice = nearest_rate(by_slice, by_slice, SPLIT_WINDOW_MS, SPLIT_COARSE_MS);
                say() << "auto: the slices agree on " << by_slice << " and not on where, so it was cut as well\n";
                std::vector<std::pair<int,int>> scaled = stretch(spans, by_slice);
                auto [shift, conf2, margin2, sigma2] = best_offset(scaled, ref_spans, ref_weights, ref_coverage);
                card.mode = "auto/drifting+recut";
                card.offset = shift;
                card.confidence = conf2;
                card.margin = margin2;
                std::vector<int> offsets = split_alignment(scaled, ref_spans, ref_weights, p, shift);
                return save(offsets, mapping, judge_parts(offsets, scaled, margin2, chunk_offsets(scaled, ref_spans, ref_weights, 8, ref_coverage)), by_slice - 1.0);
            } else {
                if (look_far()) {
                    choice = "recut";
                } else {
                    auto [r2, shift2, sigma3] = search_ratio(spans, ref_spans, ref_weights, ref_coverage, 0.94, 1.06);
                    choice = (sigma3 >= sure_sigma && sigma3 > sigma + 2.0) ? "drifting" : "shifted";
                    if (choice == "drifting") ratio = r2;
                }
            }
        }

        card.offset = offset;
        card.confidence = confidence;
        card.margin = margin;
        card.sigma = sigma;

        auto recut = [&]() {
            auto [file_spans, file_mapping] = process_spans(timestamps, true, false);
            double worst_sigma = 99.0;
            std::vector<int> joined = concat_offsets(file_spans, ref_spans, ref_weights, ref_coverage, &worst_sigma);
            if (!joined.empty()) {
                joined = split_alignment(file_spans, ref_spans, ref_weights, p, joined[0]);
                card.mode = "auto/joined";
                card.offset = joined[0];
                card.sigma = worst_sigma;
                card.margin = 1.0;
                int backing = (worst_sigma >= 4.0) ? MIN_AGREEING : 0;
                card.agreement = backing ? 1.0 : 0.0;
                Verdict verdict = judge(worst_sigma, 1.0, backing);
                // one part of five rarely proves itself alone. when none of them is weak and the whole file stands far out, that will do
                if (verdict == Verdict::Unsure && worst_sigma >= 0.8 * sure_sigma) {
                    double whole = sigma_after(file_spans, joined, ref_spans, ref_weights, ref_coverage);
                    say() << "auto: the weakest part has sigma " << worst_sigma << " and the whole file " << whole << '\n';
                    if (whole >= 1.5 * sure_sigma) {
                        card.sigma = whole;
                        verdict = Verdict::Solid;
                    }
                }
                return save(joined, file_mapping, verdict);
            }

            card.mode = "auto/recut";
            std::vector<int> offsets = split_alignment(file_spans, ref_spans, ref_weights, p, offset);
            return save(offsets, file_mapping, judge_parts(offsets, file_spans, margin, slices));
        };

        if (choice == "recut") return recut();

        auto shifted = [&]() {
            card.mode = "auto/shifted";
            card.offset = offset;
            card.confidence = confidence;
            card.margin = margin;
            card.sigma = sigma;
            card.agreement = slices.empty() ? 0.0 : (double)flat / slices.size();
            Verdict verdict = judge(sigma, margin, flat);

            std::vector<int> offsets(spans.size(), offset);
            if (verdict != Verdict::Nothing) {
                std::vector<int> tidied = split_alignment(spans, ref_spans, ref_weights, p, offset,
                REFINE_WINDOW_MS, REFINE_STEP_MS);
                if (worth_splitting(tidied, offset)) {
                    say() << "auto: one offset does not fit the whole file, splitting it\n";
                    reach_further(spans, tidied, offset, slices);
                    offsets = tidied;
                    card.mode = "auto/shifted+split";
                    verdict = judge_parts(offsets, spans, margin, slices);
                }
            }
            return save(offsets, mapping, verdict);
        };

        if (choice == "shifted") return shifted();

        if (choice == "drifting") {
            if (seen > 0) ratio = nearest_rate(ratio, seen, REFINE_WINDOW_MS, REFINE_STEP_MS);
            std::vector<std::pair<int,int>> scaled = stretch(spans, ratio);

            auto [shift, conf2, margin2, sigma2] = best_offset(scaled, ref_spans, ref_weights, ref_coverage);


            if (sigma2 < sigma + 1.0) {
                say() << "auto: the stretch does not beat the single offset, dropping it\n";
                return look_far() ? recut() : shifted();
            }

            card.mode = "auto/drifting";
            card.offset = shift;
            card.confidence = conf2;
            card.margin = margin2;
            card.sigma = sigma2;


            std::vector<Chunk> after = chunk_offsets(scaled, ref_spans, ref_weights, 8, ref_coverage);
            std::vector<double> want(after.size(), shift);
            int backing = agree_count(after, want);
            card.agreement = after.empty() ? 0.0 : (double)backing / after.size();
            say() << "auto: " << backing << " of " << after.size() << " slices back the stretch\n";

            Verdict verdict = judge(sigma2, margin2, backing);


            if (verdict != Verdict::Nothing) {
                // the slices before the stretch could not see a part sitting far out, so look again now it is undone
                if (second_part(chunk_offsets(scaled, ref_spans, ref_weights, 16, ref_coverage, CONCAT_SEARCH_MS), shift)) {
                    say() << "auto: part of the stretched file sits far from the rest, splitting it over the whole range\n";
                    std::vector<int> offsets = split_alignment(scaled, ref_spans, ref_weights, p, shift);
                    card.mode = "auto/drifting+recut";
                    return save(offsets, mapping, judge_parts(offsets, scaled, margin2, after), ratio - 1.0);
                }
                std::vector<int> tidied = split_alignment(scaled, ref_spans, ref_weights, p, shift,
                                                          REFINE_WINDOW_MS, REFINE_STEP_MS);
                if (worth_splitting(tidied, shift)) {
                    say() << "auto: the stretched file still jumps about, splitting it as well\n";
                    reach_further(scaled, tidied, shift, after);
                    card.mode = "auto/drifting+split";
                    return save(tidied, mapping, judge_parts(tidied, scaled, margin2, after), ratio - 1.0);
                }
            }

            return save_ols(ratio - 1.0, shift / 1000.0, verdict);
        }

        return recut();

    }

    return 0;
}

static std::vector<std::string> split_job(const std::string& line) {
    std::vector<std::string> tokens;
    size_t i = 0;
    while ((i = line.find_first_not_of(" \t\r", i)) != std::string::npos) {
        std::string token;
        if (line[i] == '"') {
            for (i++; i < line.size() && line[i] != '"'; i++) {
                if (line[i] == '\\' && i + 1 < line.size() && line[i + 1] == '"') i++;
                token += line[i];
            }
            i++;
        } else {
            size_t end = line.find_first_of(" \t\r", i);
            token = line.substr(i, end - i);
            i = end;
        }
        tokens.push_back(token);
    }
    return tokens;
}

static int sync_job(int argc, const char *argv[]) {
    Retry retry;
    int code;
    do code = run(argc, argv, retry);
    while (code == AGAIN);
    return code;
}

static int run_batch() {
    std::string line;
    while (std::getline(std::cin, line)) {
        std::vector<std::string> tokens = split_job(line);
        if (tokens.empty()) continue;
        tokens.push_back("--json");

        std::vector<const char*> argv;
        argv.push_back("lapse");
        for (auto& t : tokens) argv.push_back(t.c_str());

        std::ostringstream captured;
        std::streambuf* old = std::cout.rdbuf(captured.rdbuf());
        int code = 1;
        try {
            code = sync_job((int)argv.size(), argv.data());
        } catch (const std::exception& e) {
            std::cerr << e.what() << '\n';
        }
        std::cout.rdbuf(old);

        // --undo works without a word on stdout, that is not a failed job
        if (!captured.str().empty()) std::cout << captured.str();
        else std::cout << (code == 0 ? "{\"error\":false}\n" : "{\"error\":true}\n");
        std::cout.flush();
    }
    return 0;
}

int main(int argc, const char *argv[]) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
#endif
    try {
        bool batch = argc > 1 && std::string(argv[1]) == "--batch";
        int result = batch ? run_batch() : sync_job(argc, argv);
        silero_close();
        return result;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
