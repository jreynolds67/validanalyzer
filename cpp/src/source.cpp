#include "valid/source.hpp"
#include "valid/subprocess.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <thread>


namespace valid::source {

namespace {

// Lag behind real time beyond which pacing re-anchors to now.
constexpr double kMaxLagS = 0.5;

double wall_now() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

std::string run(const std::string& cmd) {
    std::string out;
    std::FILE* p = proc::open(cmd, false);
    if (!p) return out;
    char buf[512];
    while (std::fgets(buf, sizeof buf, p)) out += buf;
    proc::close(p);
    return out;
}

std::string value(const std::string& text, const std::string& key) {
    const auto at = text.find(key + "=");
    if (at == std::string::npos) return {};
    const auto from = at + key.size() + 1;
    auto to = text.find_first_of("\r\n", from);
    return text.substr(from, to == std::string::npos ? std::string::npos : to - from);
}

}  // namespace

std::string shell_quote(const std::string& s) {
#ifdef _WIN32
    std::string q = "\"";
    for (char c : s) { if (c == '"') q += "\\\""; else q += c; }
    return q + "\"";
#else
    std::string q = "'";
    for (char c : s) { if (c == '\'') q += "'\\''"; else q += c; }
    return q + "'";
#endif
}

FileSource::FileSource(FileOptions opt) : opt_(std::move(opt)) {
    if (opt_.audio_path.empty()) opt_.audio_path = opt_.path;
    for (const auto* f : {&opt_.path, &opt_.audio_path})
        if (!std::filesystem::exists(*f)) throw SourceError("file not found: '" + *f + "'");
    const std::string v = run("ffprobe -v error -select_streams v:0 -show_entries "
                              "stream=width,height,r_frame_rate,avg_frame_rate,field_order,start_time,color_space -of default=nw=1 " + shell_quote(opt_.path));
    const std::string a = run("ffprobe -v error -select_streams a:0 -show_entries stream=sample_rate,start_time "
                              "-of default=nw=1 " + shell_quote(opt_.audio_path));
    const std::string tracks = run("ffprobe -v error -select_streams a -show_entries stream=channels -of csv=p=0 " +
                                   shell_quote(opt_.audio_path));
    int total = 0;
    for (std::size_t pos = 0; pos < tracks.size();) {
        auto eol = tracks.find('\n', pos);
        int c = 0;
        // Only a line that starts with the number: ffprobe 9 prints an
        // empty line first, and %d would skip it and count a track twice.
        if (std::isdigit(static_cast<unsigned char>(tracks[pos])) && std::sscanf(tracks.c_str() + pos, "%d", &c) == 1 && c > 0) { ++tracks_; total += c; }
        if (eol == std::string::npos) break;
        pos = eol + 1;
    }
    if (std::sscanf(value(v, "width").c_str(), "%d", &fmt_.width) != 1 ||
        std::sscanf(value(v, "height").c_str(), "%d", &fmt_.height) != 1 ||
        std::sscanf(value(v, "r_frame_rate").c_str(), "%d/%d", &fmt_.fps_num, &fmt_.fps_den) != 2 ||
        fmt_.fps_num <= 0 || fmt_.fps_den <= 0)
        throw SourceError("cannot read video stream of '" + opt_.path + "' (is ffprobe on PATH?)");
    if (tracks_ == 0 || std::sscanf(value(a, "sample_rate").c_str(), "%d", &fmt_.sample_rate) != 1)
        throw SourceError("no audio in '" + opt_.audio_path + "'");
    fmt_.audio_channels = total;
    const std::string field = value(v, "field_order");
    fmt_.progressive = field.empty() || field == "progressive" || field == "unknown";
    if (!fmt_.progressive) {
        // "tt" and "tb": upper field first; "bb" and "bt": lower. The second
        // letter is no field order: ffmpeg 8 writes "tb" for interleaved
        // upper-first pictures, as Matroska's 9 and QuickTime's "spatial
        // first line early" are. Some decoders give the field rate as
        // r_frame_rate.
        int an = 0, ad = 0;
        if (std::sscanf(value(v, "avg_frame_rate").c_str(), "%d/%d", &an, &ad) == 2 && an > 0 && ad > 0 &&
            std::abs(fmt_.fps() * ad / an - 2.0) < 0.02) {
            // fmt_ already counts fields
        } else {
            fmt_.fps_num *= 2;   // pictures, see profile::InputFormat
        }
        fields_ = 2;
        first_field_ = field[0] == 'b' ? 1 : 0;
        fmt_.by_field = true;
    }
    // An untagged file is decoded as the broadcast convention for its size
    // (BT.709 from 720 lines, BT.601 below) rather than whatever this
    // ffmpeg build assumes: an untagged copy of the reference read
    // +0.04 ms differently on the Mac (audit 3).
    const std::string cs = value(v, "color_space");
    if (cs.empty() || cs == "unknown" || cs == "reserved")
        in_matrix_ = fmt_.height >= 720 ? "bt709" : "bt601";

    // Audio: the whole file up front (a recording is small next to its
    // video); video is streamed.
    std::string map = " -map 0:a:0";
    if (tracks_ > 1) {
        std::string g;
        for (int i = 0; i < tracks_; ++i) g += "[0:a:" + std::to_string(i) + "]";
        map = " -filter_complex " + shell_quote(g + "amerge=inputs=" + std::to_string(tracks_) + "[a]") +
              " -map " + shell_quote("[a]");
    }
    std::FILE* p = proc::open("ffmpeg -nostdin -v error -i " + shell_quote(opt_.audio_path) + map +
                              " -f f64le -acodec pcm_f64le -", false);
    if (!p) throw SourceError("cannot start ffmpeg (is it on PATH?)");
    double buf[4096];
    std::size_t n;
    while ((n = std::fread(buf, sizeof(double), 4096, p)) > 0) audio_.insert(audio_.end(), buf, buf + n);
    proc::close(p);
    // Put audio on the video's timeline: a recorder may start the audio
    // track later (or earlier) than the first frame, recorded as the
    // streams' start times. Frame 0 is t = 0, so audio is padded with
    // silence or trimmed by the difference. Only within one file; separate
    // files share no timeline.
    if (opt_.audio_path == opt_.path) {
        double vs = 0, as = 0;
        if (std::sscanf(value(v, "start_time").c_str(), "%lf", &vs) == 1 &&
            std::sscanf(value(a, "start_time").c_str(), "%lf", &as) == 1) {
            const long long shift = std::llround((as - vs) * fmt_.sample_rate);
            const auto nch = static_cast<std::size_t>(fmt_.audio_channels);
            if (shift > 0)
                audio_.insert(audio_.begin(), static_cast<std::size_t>(shift) * nch, 0.0);
            else if (shift < 0)
                audio_.erase(audio_.begin(),
                             audio_.begin() + static_cast<std::ptrdiff_t>(
                                                  std::min(audio_.size(), static_cast<std::size_t>(-shift) * nch)));
            audio_shift_s_ = static_cast<double>(shift) / fmt_.sample_rate;
        }
    }
    n_samples_ = audio_.size() / static_cast<std::size_t>(fmt_.audio_channels);

    // A variable-frame-rate file (a phone's screen or camera recording)
    // is read frame by frame at its own timestamps: ffmpeg's constant-rate
    // conversion would repeat and drop frames onto the r_frame_rate grid,
    // moving each picture by up to a frame (glass_ref.mov: 735 frames read
    // as 1900 at 120 fps, and a fade's shape fitted to repeated frames).
    {
        int an = 0, ad = 0;
        const bool avg_ok = std::sscanf(value(v, "avg_frame_rate").c_str(), "%d/%d", &an, &ad) == 2 && an > 0 && ad > 0;
        if (avg_ok && std::abs(static_cast<double>(an) / ad - frame_fps()) > 0.01 * frame_fps()) {
            double vs = 0;
            std::sscanf(value(v, "start_time").c_str(), "%lf", &vs);
            const std::string t = run("ffprobe -v error -select_streams v:0 -show_entries frame=best_effort_timestamp_time "
                                      "-of csv=p=0 " + shell_quote(opt_.path));
            for (std::size_t pos = 0; pos < t.size();) {
                double x = 0;
                if (std::sscanf(t.c_str() + pos, "%lf", &x) == 1) pts_.push_back(x - vs);
                const auto eol = t.find('\n', pos);
                if (eol == std::string::npos) break;
                pos = eol + 1;
            }
            if (!pts_.empty()) pass_len_ = pts_.back() + 1.0 / frame_fps();
        }
    }
    if (n_samples_ == 0) throw SourceError("audio of '" + opt_.audio_path + "' decoded to nothing");

    // Preview chroma (4:2:0, stacked under the luma) needs even sizes.
    chroma_rows_ = fmt_.width % 2 == 0 && fmt_.height % 2 == 0 ? fmt_.height / 2 : 0;
    frame_.resize(static_cast<std::size_t>(fmt_.width) * (fmt_.height + chroma_rows_));
    open_video();
}

FileSource::~FileSource() { close_video(); }

double FileSource::frame_time(long long k) const {
    if (pts_.empty() || k < 0) return static_cast<double>(k) / frame_fps();
    if (k < static_cast<long long>(pts_.size())) return pts_[static_cast<std::size_t>(k)];
    return pass_len_ + static_cast<double>(k - static_cast<long long>(pts_.size())) / frame_fps();
}

void FileSource::open_video() {
    // crop: some decoders (HEVC from iOS) hand over the coded raster, a few
    // pixels larger than the display size; pad: a QuickTime clean-aperture
    // crop is undone. Each is a no-op when sizes already match.
    const std::string W = std::to_string(fmt_.width), H = std::to_string(fmt_.height);
    const std::string matrix = in_matrix_.empty() ? std::string() : "in_color_matrix=" + in_matrix_ + ":";
    const std::string vf = "scale=" + matrix + "in_range=tv:out_range=pc,crop='min(iw," + W + ")':'min(ih," + H + ")',pad=" + W +
                           ":" + H + ":(ow-iw)/2:(oh-ih)/2";
    // The luma the analysis reads is the -pix_fmt gray conversion, exactly
    // as python_deprecated/filemode decodes it: the yuv420p luma plane is not bit-identical on
    // every ffmpeg build (it moved the 720p reference reading by 0.05 ms on
    // the Mac). The preview's chroma is converted separately and stacked
    // under the luma as one gray picture: Y rows, then rows of Cb|Cr.
    std::string graph;
    if (chroma_rows_ > 0)
        graph = "-filter_complex " +
                shell_quote("[0:v:0]split[a][b];[a]" + vf + ",format=gray[y];[b]" + vf +
                            ",format=yuv420p,extractplanes=u+v[u][v];[u][v]hstack[c];[y][c]vstack,format=gray[out]") +
                " -map " + shell_quote("[out]");
    else
        graph = "-map 0:v:0 -vf " + shell_quote(vf);
    // -v fatal: closing the pipe early (stop, or the end of a short audio
    // track) makes ffmpeg report a broken pipe, which is expected. A file
    // that fails to decode simply ends the stream.
    video_ = proc::open("ffmpeg -nostdin -v fatal -noautorotate -i " + shell_quote(opt_.path) + " " + graph +
                        (pts_.empty() && fields_ == 1 ? "" : " -fps_mode passthrough") + " -pix_fmt gray -f rawvideo -", false);
    if (!video_) throw SourceError("cannot start ffmpeg (is it on PATH?)");
}

void FileSource::close_video() {
    if (video_) proc::close(video_);
    video_ = nullptr;
}

std::string FileSource::describe() const {
    std::string d = "file '" + opt_.path + "'";
    if (opt_.audio_path != opt_.path) d += " with audio from '" + opt_.audio_path + "'";
    if (tracks_ > 1) d += " (" + std::to_string(tracks_) + " audio tracks merged in order)";
    if (opt_.realtime) d += ", realtime";
    if (opt_.loop) d += ", looping";
    if (audio_shift_s_ != 0) {
        char b[64];
        std::snprintf(b, sizeof b, ", audio track offset %+.6f s", audio_shift_s_);
        d += b;
    }
    return d;
}

Unit FileSource::next() {
    Unit u;
    if (stopped()) { u.text = "stopped"; return u; }
    if (pending_discontinuity_) {
        pending_discontinuity_ = false;
        u.kind = Unit::Kind::Discontinuity;
        u.t_s = pass_t0_;
        u.text = "file looped (pass " + std::to_string(pass_ + 1) + ")";
        return u;
    }

    if (field_pending_) {
        field_pending_ = false;
        pace(frame_t_ + 0.5 / frame_fps());
        if (stopped()) { u.text = "stopped"; return u; }
        return picture(1);
    }

    if (audio_pending_) {
        audio_pending_ = false;
        const double fs = fmt_.sample_rate;
        const auto s0 = static_cast<std::size_t>(std::floor(frame_time(k_ - 1) * fs));
        const auto s1 = std::min(n_samples_, static_cast<std::size_t>(std::floor(frame_time(k_) * fs)));
        if (s1 > s0) {
            const auto ch = static_cast<std::size_t>(fmt_.audio_channels);
            u.kind = Unit::Kind::Audio;
            u.t_s = pass_t0_ + static_cast<double>(s0) / fs;
            u.audio = std::span<const double>(audio_.data() + s0 * ch, (s1 - s0) * ch);
            u.channels = fmt_.audio_channels;
            return u;
        }
    }

    if (!video_ || std::fread(frame_.data(), 1, frame_.size(), video_) != frame_.size()) {
        close_video();
        if (!opt_.loop || k_ == 0) { u.text = "end of file"; return u; }
        // Next pass: a new stream as far as measurement is concerned. Its
        // timestamps continue so the stream clock stays monotonic.
        pass_t0_ += pts_.empty() ? static_cast<double>(k_) / frame_fps() : pass_len_;
        k_ = 0;
        ++pass_;
        open_video();
        pending_discontinuity_ = true;
        return next();
    }

    frame_t_ = pass_t0_ + frame_time(k_);
    pace(frame_t_);
    if (stopped()) { u.text = "stopped"; return u; }
    ++k_;
    audio_pending_ = true;
    field_pending_ = fields_ == 2;
    return picture(0);
}

void FileSource::pace(double t) {
    if (opt_.realtime) {
        if (wall_t0_ < 0) wall_t0_ = wall_now() - t;
        // Far behind the wall clock (the computer slept, the process was
        // paused): pick up from now instead of racing through the backlog,
        // which played the preview at ~3x until it caught up (Jack, Dec 13).
        if (wall_now() - (wall_t0_ + t) > kMaxLagS) wall_t0_ = wall_now() - t;
        for (double wait; (wait = wall_t0_ + t - wall_now()) > 0;) {
            if (stopped()) return;
            std::this_thread::sleep_for(std::chrono::duration<double>(std::min(wait, 0.05)));
        }
    }
}

Unit FileSource::picture(int nth) {
    Unit u;
    u.kind = Unit::Kind::Frame;
    u.t_s = frame_t_;
    u.frame = {frame_.data(), fmt_.width, fmt_.height, fmt_.width};
    if (fields_ == 2) {
        if (nth == 1) u.t_s += 0.5 / frame_fps();
        picture_.assign(frame_.begin(), frame_.begin() + static_cast<std::ptrdiff_t>(fmt_.width) * fmt_.height);
        video::fill_other_field(picture_.data(), fmt_.width, fmt_.height, nth == 0 ? first_field_ : 1 - first_field_);
        u.frame.data = picture_.data();
    }
    if (want_color() && chroma_rows_ > 0) {
        // Each chroma row is Cb (width/2) then Cr (width/2).
        u.frame.cb = frame_.data() + static_cast<std::size_t>(fmt_.width) * fmt_.height;
        u.frame.cr = u.frame.cb + fmt_.width / 2;
        u.frame.chroma_width = fmt_.width / 2;
        u.frame.chroma_height = chroma_rows_;
        u.frame.chroma_stride = fmt_.width;
    }
    return u;
}

}  // namespace valid::source
