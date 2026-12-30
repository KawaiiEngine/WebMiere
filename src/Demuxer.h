
// Copyright (c) 2026 KawaiiEngine (Sashimiso)
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.



#ifndef WEBMIERE_DEMUXER_H
#define WEBMIERE_DEMUXER_H

#include <cstdint>
#include <string>


#include "PrSDKTypes.h"
#include "WebMiereLimits.h"
#include "AacTimeline.h"


enum WebMiereCodec
{
	WEBMIERE_CODEC_UNKNOWN = 0,
	WEBMIERE_CODEC_VP9,
	WEBMIERE_CODEC_AV1,
	WEBMIERE_CODEC_OPUS,
	WEBMIERE_CODEC_AAC,
	WEBMIERE_CODEC_OTHER
};


struct MediaProbeInfo
{

	bool		hasVideo;
	bool		hasAlpha;
	WebMiereCodec	videoCodec;
	int			width;
	int			height;
	int			frameRateNum;
	int			frameRateDen;
	int64_t		numFrames;
	int			avPixelFormat;
	bool		isYuv420p8;


	int			audioStreamCount;
	struct AudioStreamProbeInfo
	{
		int			ffmpegStreamIndex;
		WebMiereCodec	codec;
		int			sampleRate;
		int			channels;
		int64_t		sourceSampleFrames;
		int64_t		startTime;
		int			timeBaseNum;
		int			timeBaseDen;
		int			initialPaddingSamples;
		int			seekPrerollSamples;
		AacTimeline	aac;
	} audioStreams[kWebMiereMaxAudioStreams];
};


bool ProbeMedia(const prUTF16Char *path, MediaProbeInfo *out, std::string *errMsg);

#endif
