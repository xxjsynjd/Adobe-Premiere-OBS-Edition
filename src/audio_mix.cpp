#include "audio_mix.hpp"

#include <cmath>
#include <cstdio>
#include <vector>

namespace pr {

static std::string f4(double v) {
    char b[64];
    snprintf(b, sizeof(b), "%.4f", v);
    return b;
}

std::string build_audio_command(const Timeline &tl, const AudioMixOpts &opt, const std::string &out_path,
                                int *out_clip_count) {
    double trim_in = opt.trim_in > 0 ? opt.trim_in : 0.0;
    double trim_out = opt.trim_out > 0 ? opt.trim_out : tl.duration;
    double total = std::max(0.01, trim_out - trim_in);

    std::string cmd = "ffmpeg -y -hide_banner -nostdin -v error";

    std::vector<std::string> filters;
    std::vector<std::string> parts;
    int n = 0;
    for (const auto &a : tl.audio_clips) {
        if (a.local_path.empty() || a.muted)
            continue;
        double s = std::max(a.start, trim_in);
        double e = std::min(a.end, trim_in + total);
        double dur = e - s;
        if (dur <= 0.02)
            continue;
        double src_in = a.in_point + std::max(0.0, trim_in - a.start);
        int delay_ms = (int)lround(s * 1000);

        cmd += " -i '" + a.local_path + "'";
        filters.push_back("[" + std::to_string(n) + ":a]atrim=start=" + f4(src_in) +
                          ":duration=" + f4(dur) +
                          ",asetpts=PTS-STARTPTS,aresample=" + std::to_string(opt.sample_rate) +
                          ",adelay=delays=" + std::to_string(delay_ms) + ":all=1[au" +
                          std::to_string(n) + "]");
        parts.push_back("[au" + std::to_string(n) + "]");
        ++n;
    }
    if (n == 0)
        return std::string();

    std::string fc;
    for (const auto &f : filters)
        fc += f + ";";
    if (n == 1) {
        fc += parts[0] + "apad,atrim=0:" + f4(total) + "[aout]";
    } else {
        std::string all;
        for (auto &p : parts)
            all += p;
        fc += all + "amix=inputs=" + std::to_string(n) + ":duration=longest:normalize=0,apad,atrim=0:" +
              f4(total) + "[aout]";
    }

    cmd += " -filter_complex \"" + fc + "\" -map \"[aout]\" -ar " + std::to_string(opt.sample_rate) +
           " -ac 2 -c:a pcm_s16le -t " + f4(total) + " '" + out_path + "'";
    if (out_clip_count)
        *out_clip_count = n;
    return cmd;
}

}  // namespace pr
