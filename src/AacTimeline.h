// Copyright (c) 2026 KawaiiEngine (Sashimiso)
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once
#include <cstdint>
#include <limits>
extern "C" {
#include <libavcodec/codec_par.h>
#include <libavutil/mathematics.h>
}

// Apply the same AudioSpecificConfig checks during probe, open and seek-to-head.
inline bool SupportedAac(const AVCodecParameters* par) noexcept
{
    if (!par || par->codec_id != AV_CODEC_ID_AAC || par->profile != AV_PROFILE_AAC_LOW ||
        par->ch_layout.order != AV_CHANNEL_ORDER_NATIVE ||
        par->ch_layout.u.mask != AV_CH_LAYOUT_STEREO ||
        (par->frame_size && par->frame_size != 1024) ||
        (par->initial_padding && par->initial_padding != 1024) ||
        !par->extradata || par->extradata_size < 2)
        return false;

    // LC, indexed sample rate, stereo, 1024 samples per AU.
    const int config = (par->extradata[0] << 8) | par->extradata[1];
    return (par->sample_rate == 44100 && config == 0x1210) ||
           (par->sample_rate == 48000 && config == 0x1190);
}

// Trivially copyable: this also lives in Premiere's zero-initialized handle.
struct AacTimeline
{
    int64_t firstPts;        // First full, presented AU, after any initial skip
    int64_t firstPacketPts;  // May be one complete AU earlier
    int64_t length;          // Exclusive end, in stereo sample frames
    int timeBaseNum;
    int timeBaseDen;
    int sampleRate;

    AVRational unitTimeBase() const noexcept { return {1024, sampleRate}; }
};

// Matroska ticks may be rounded. Determine an AU ordinal from the difference
// between timestamps, never the exact sample offset from a rounded timestamp.
inline bool AacPacketIndex(const AacTimeline& timeline, int64_t pts, int64_t& index) noexcept
{
    constexpr auto min64 = (std::numeric_limits<int64_t>::min)();
    constexpr auto max64 = (std::numeric_limits<int64_t>::max)();
    const int64_t origin = timeline.firstPts;
    if (pts == min64 || origin == min64 ||
        (origin > 0 && pts < min64 + origin) || (origin < 0 && pts > max64 + origin) ||
        timeline.timeBaseNum <= 0 || timeline.timeBaseDen <= 0 ||
        (timeline.sampleRate != 44100 && timeline.sampleRate != 48000) ||
        int64_t(timeline.timeBaseNum) * 2 * timeline.sampleRate >= int64_t(timeline.timeBaseDen) * 1024)
        return false;
    const AVRational tb{timeline.timeBaseNum, timeline.timeBaseDen};
    const AVRational au = timeline.unitTimeBase();
    const int64_t delta = pts - origin;
    const int64_t ordinal = av_rescale_q(delta, tb, au);
    if (ordinal < -1 || ordinal > max64 / 1024 - 1)
        return false;
    const int64_t tick = av_rescale_q(ordinal, au, tb);
    if (tick == min64 || tick == max64 || delta < tick - 1 || delta > tick + 1)
        return false;
    index = ordinal;
    return true;
}
