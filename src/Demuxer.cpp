
// Copyright (c) 2026 KawaiiEngine (Sashimiso)
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.



#define __STDC_CONSTANT_MACROS

#include "Demuxer.h"
#include "WebMiereLimits.h"
#include "WebMiereColorPolicy.h"
#include "MatroskaIndex.h"

#include <windows.h>
#include <cstring>
#include <memory>

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/pixdesc.h>
#include <libavutil/channel_layout.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/opt.h>
#include <libavutil/parseutils.h>
}


namespace {
struct AVFormatInputDeleter
{
	void operator()(AVFormatContext *p) const noexcept
	{
		if (p)
		{
			avformat_close_input(&p);
		}
	}
};
using AVFormatInputGuard = std::unique_ptr<AVFormatContext, AVFormatInputDeleter>;

// Install before opening the protocol. Dormant for ordinary Opus files.
// A malformed/empty index can otherwise make the seek itself scan to EOF,
// before control returns to the packet limit in AacHeadOrTail.
struct ProbeReadBudget
{
	AVIOContext* io = nullptr;
	int64_t start = 0;
	int64_t limit = 256LL*1024*1024;
	static int Check(void* opaque) noexcept
	{
		const auto* budget = static_cast<const ProbeReadBudget*>(opaque);
		return budget->io && budget->io->bytes_read - budget->start >= budget->limit;
	}
};
}


static void Utf16ToUtf8(const prUTF16Char *src, std::string &out)
{
	out.clear();
	if (src == nullptr)
	{
		return;
	}
	const wchar_t *w = reinterpret_cast<const wchar_t*>(src);
	int needed = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
	if (needed <= 1)
	{
		return;
	}
	out.resize(static_cast<size_t>(needed));
	int written = WideCharToMultiByte(CP_UTF8, 0, w, -1, &out[0], needed, nullptr, nullptr);
	if (written <= 1)
	{
		out.clear();
		return;
	}
	out.resize(static_cast<size_t>(written - 1));
}


static WebMiereCodec MapCodec(int avCodecId)
{
	switch (avCodecId)
	{
		case AV_CODEC_ID_VP9:	return WEBMIERE_CODEC_VP9;
		case AV_CODEC_ID_AV1:	return WEBMIERE_CODEC_AV1;
		case AV_CODEC_ID_OPUS:	return WEBMIERE_CODEC_OPUS;
		case AV_CODEC_ID_AAC:	return WEBMIERE_CODEC_AAC;
		default:				return WEBMIERE_CODEC_OTHER;
	}
}


static bool IsSupportedVideoCodec(WebMiereCodec codec)
{
	return codec == WEBMIERE_CODEC_VP9 ||
		   codec == WEBMIERE_CODEC_AV1;
}


namespace {
// Matroska often leaves AVStream::duration unset. FFmpeg writes the nominal
// end of each track as DURATION. Keep video frames and Opus samples on
// independent timelines, without a packet scan when opening the file.
int64_t TrackDuration(const AVFormatContext* fmt, const AVStream* st, AVRational unit)
{
	if (st->duration > 0)
		return av_rescale_q(st->duration,st->time_base,unit);
	const auto* tag = av_dict_get(st->metadata,"DURATION",nullptr,0);
	int64_t end = 0;
	if (tag && std::strchr(tag->value,':') && av_parse_time(&end,tag->value,1) == 0 &&
		end > 0 && (fmt->duration <= 0 || end-1000 <= fmt->duration))
	{
		const int64_t start = st->start_time > 0 ?
			av_rescale_q(st->start_time,st->time_base,AV_TIME_BASE_Q) : 0;
		if (start >= 0 && start < end)
			return av_rescale_q(end-start,AV_TIME_BASE_Q,unit);
	}
	return 0;
}

// A missing video duration must not turn an Opus overhang into picture
// frames. Load the native Cues at the start timestamp, then jump directly
// to the last indexed keyframe. Never build an index by seeking past it.
int64_t IndexedVideoFrames(AVFormatContext* fmt, int video, const char* path,
	AVRational rate)
{
	AVStream* st = fmt->streams[video];
	const int64_t start = st->start_time;
	MatroskaIndex cues;
	if (start == AV_NOPTS_VALUE || !fmt->pb || !(fmt->pb->seekable & AVIO_SEEKABLE_NORMAL) ||
		!cues.Check(path) || av_seek_frame(fmt,video,start,AVSEEK_FLAG_BACKWARD) < 0) return 0;
	const int count = avformat_index_get_entries_count(st);
	if (count < 2) return 0;
	const auto* entry = avformat_index_get_entry(st,count-1);
	if (!entry || !(entry->flags & AVINDEX_KEYFRAME) || entry->timestamp <= start) return 0;
	const int64_t cue = entry->timestamp;
	if (av_seek_frame(fmt,video,cue,AVSEEK_FLAG_BACKWARD) < 0) return 0;

	auto release = [](AVPacket* p) { av_packet_free(&p); };
	std::unique_ptr<AVPacket,decltype(release)> pkt(av_packet_alloc(),release);
	if (!pkt) return 0;
	int64_t last = AV_NOPTS_VALUE;
	for (int n = 0; n < 8192; ++n)
	{
		av_packet_unref(pkt.get());
		const int rc = av_read_frame(fmt,pkt.get());
		if (rc == AVERROR_EOF)
		{
			if (last < cue || (start < 0 && last > INT64_MAX+start)) return 0;
			const int64_t frame = av_rescale_q(last-start,st->time_base,av_inv_q(rate));
			return frame >= 0 && frame < INT64_MAX ? frame+1 : 0;
		}
		if (rc < 0) return 0;
		if (pkt->stream_index != video) continue;
		if (pkt->pts == AV_NOPTS_VALUE || (pkt->flags & AV_PKT_FLAG_CORRUPT)) return 0;
		if (pkt->pts > last) last = pkt->pts;
	}
	return 0;
}

struct AacEnd
{
	int64_t index = -2, pts = AV_NOPTS_VALUE, duration = 0, pos = -1;
	int size = 0;
	uint32_t discard = 0;
};

bool AacDecoderAvailable()
{
	const AVCodec* decoder = avcodec_find_decoder(AV_CODEC_ID_AAC);
	if (!decoder) return false;
	AVCodecContext* ctx = avcodec_alloc_context3(decoder);
	const bool supported = ctx && ctx->priv_data &&
		av_opt_find(ctx->priv_data,"webmiere_pns_pts",nullptr,0,0);
	avcodec_free_context(&ctx);
	return supported;
}

bool ReadAacTrim(const AVPacket* pkt, uint32_t& skip, uint32_t& discard)
{
	if (pkt->pts == AV_NOPTS_VALUE || pkt->size <= 0 || (pkt->flags & AV_PKT_FLAG_CORRUPT) ||
		av_packet_get_side_data(pkt,AV_PKT_DATA_NEW_EXTRADATA,nullptr) ||
		av_packet_get_side_data(pkt,AV_PKT_DATA_PARAM_CHANGE,nullptr)) return false;
	size_t bytes = 0;
	const auto* trim = av_packet_get_side_data(pkt,AV_PKT_DATA_SKIP_SAMPLES,&bytes);
	if (trim && bytes < 10) return false;
	skip = trim ? AV_RL32(trim) : 0;
	discard = trim ? AV_RL32(trim+4) : 0;
	return true;
}

bool AppendAacEnd(const AacTimeline& t, const AVPacket* pkt, uint32_t skip,
	uint32_t discard, AacEnd& end)
{
	int64_t index;
	if (!AacPacketIndex(t,pkt->pts,index) ||
		(skip && (index != -1 || skip != 1024)) ||
		(end.index != -2 && index != end.index+1) ||
		end.discard || discard >= 1024) return false;
	end = {index,pkt->pts,pkt->duration,pkt->pos,pkt->size,discard};
	return true;
}

bool AacHeadOrTail(AVFormatContext* fmt, int video, MediaProbeInfo& info, AVPacket* pkt,
	bool head, AacEnd* ends, int64_t& videoPts)
{
	int seen[kWebMiereMaxAudioStreams] = {};
	int complete = 0;
	// Keep the short header bound. At the tail, count packets without
	// timeline progress instead of rejecting a valid but densely interleaved
	// GOP. The shared byte budget still applies to the entire AAC probe.
	for (int idle = 0; idle < 8192; ++idle)
	{
		av_packet_unref(pkt);
		const int result = av_read_frame(fmt,pkt);
		if (result < 0) return !head && result == AVERROR_EOF && videoPts != AV_NOPTS_VALUE;
		if (pkt->stream_index == video && pkt->pts != AV_NOPTS_VALUE &&
			(videoPts == AV_NOPTS_VALUE || (head ? pkt->pts < videoPts : pkt->pts > videoPts)))
		{
			videoPts = pkt->pts;
			if (!head) idle = 0;
		}
		for (int i = 0; i < info.audioStreamCount; ++i)
		{
			auto& audio = info.audioStreams[i];
			if (pkt->stream_index != audio.ffmpegStreamIndex) continue;
			uint32_t skip, discard;
			if (!ReadAacTrim(pkt,skip,discard)) return false;
			auto& t = audio.aac;
			const int pad = audio.initialPaddingSamples / 1024;
			if (head)
			{
				if (skip != static_cast<uint32_t>(seen[i] == 0 ? audio.initialPaddingSamples : 0))
					return false;
				if (seen[i] == 0) t.firstPacketPts = pkt->pts;
				if (seen[i] == pad)
				{
					t.firstPts = pkt->pts;
					int64_t first;
					if (!AacPacketIndex(t,t.firstPacketPts,first) || first != -pad) return false;
					++complete;
				}
				if (seen[i] >= pad)
				{
					int64_t index;
					if (!AacPacketIndex(t,pkt->pts,index) || index != seen[i]-pad) return false;
				}
				++seen[i];
			}
			else
			{
				if (!AppendAacEnd(t,pkt,skip,discard,ends[i])) return false;
				idle = 0;
			}
			break;
		}
		if (head && videoPts != AV_NOPTS_VALUE && complete == info.audioStreamCount) return true;
	}
	return false;
}

// A continuous, aligned track can finish before the last video Cue. Binary
// search the already loaded Cues for the last interval containing this track.
// Only that interval needs a full tail read. No duration tag or decode needed.
bool FindEarlierAacEnd(AVFormatContext* fmt, int video, int64_t tailSeek,
	const MediaProbeInfo::AudioStreamProbeInfo& audio, AVPacket* pkt, AacEnd& end)
{
	AVStream* st = fmt->streams[video];
	int lo = 0;
	int hi = av_index_search_timestamp(st,tailSeek,AVSEEK_FLAG_BACKWARD);
	const int64_t margin = av_rescale_q(250, {1,1000}, st->time_base);
	if (hi <= 0 || margin <= 0) return false;
	for (;;)
	{
		const bool final = hi-lo == 1;
		const int mid = lo+(hi-lo)/2;
		const auto* from = avformat_index_get_entry(st,mid);
		const auto* until = avformat_index_get_entry(st,final ? hi : mid);
		if (!from || !until || from->timestamp == AV_NOPTS_VALUE ||
			until->timestamp > INT64_MAX-margin) return false;
		// Seek/read can invalidate pointers into the index.
		const int64_t start = from->timestamp, stop = until->timestamp+margin;
		av_packet_unref(pkt);
		if (av_seek_frame(fmt,video,start,AVSEEK_FLAG_BACKWARD) < 0) return false;
		AacEnd window;
		bool complete = false;
		for (int idle = 0; idle < 8192; ++idle)
		{
			av_packet_unref(pkt);
			const int result = av_read_frame(fmt,pkt);
			if (result < 0)
			{
				if (result != AVERROR_EOF) return false;
				complete = true;
				break;
			}
			if (pkt->stream_index == audio.ffmpegStreamIndex)
			{
				uint32_t skip, discard;
				if (!ReadAacTrim(pkt,skip,discard) ||
					!AppendAacEnd(audio.aac,pkt,skip,discard,window)) return false;
				idle = 0;
				if (!final && window.index >= 0) { complete = true; break; }
			}
			if (pkt->stream_index == video && pkt->pts >= stop)
			{
				complete = true;
				break;
			}
		}
		if (!complete) return false;
		if (final)
		{
			end = window;
			return end.index >= 0;
		}
		if (window.index >= 0) lo = mid;
		else hi = mid;
	}
}

bool ProbeAac(AVFormatContext* fmt, int video, const char* path, MediaProbeInfo& info)
{
	MatroskaIndex mkv;
	if (!fmt->pb || !(fmt->pb->seekable & AVIO_SEEKABLE_NORMAL) || fmt->duration <= 0 ||
		!AacDecoderAvailable() || !mkv.Check(path,info.audioStreamCount)) return false;
	const AVRational vtb = fmt->streams[video]->time_base;
	const AVRational fr = {info.frameRateNum,info.frameRateDen};
	if (vtb.num <= 0 || vtb.den <= 0) return false;
	AacEnd ends[kWebMiereMaxAudioStreams];
	int64_t firstVideo = AV_NOPTS_VALUE, lastVideo = AV_NOPTS_VALUE;
	auto release = [](AVPacket* p) { av_packet_free(&p); };
	std::unique_ptr<AVPacket,decltype(release)> pkt(av_packet_alloc(),release);
	if (!pkt || !AacHeadOrTail(fmt,video,info,pkt.get(),true,ends,firstVideo)) return false;
	av_packet_unref(pkt.get());
	const int64_t nearEnd = av_rescale_q(fmt->duration > 500000 ? fmt->duration-500000 : 0,
		AV_TIME_BASE_Q,vtb);
	if (nearEnd < 0 || firstVideo > INT64_MAX-nearEnd ||
		av_seek_frame(fmt,video,firstVideo+nearEnd,AVSEEK_FLAG_BACKWARD) < 0 ||
		!AacHeadOrTail(fmt,video,info,pkt.get(),false,ends,lastVideo)) return false;

	// The last video timestamp may be seconds earlier than the audio end.
	if (lastVideo < firstVideo || (firstVideo < 0 && lastVideo > INT64_MAX+firstVideo)) return false;
	const int64_t lastFrame = av_rescale_q(lastVideo-firstVideo,vtb,av_inv_q(fr));
	if (lastFrame < 0 || lastFrame == INT64_MAX) return false;
	info.numFrames = lastFrame+1;
	for (int i = 0; i < info.audioStreamCount; ++i)
	{
		auto& audio = info.audioStreams[i];
		auto& t = audio.aac;
		auto& end = ends[i];
		const AVRational tb = {audio.timeBaseNum,audio.timeBaseDen};
		const int64_t origin = av_rescale_q(firstVideo,vtb,tb);
		if (origin == INT64_MIN || origin == INT64_MAX ||
			t.firstPts < origin-1 || t.firstPts > origin+1) return false;
		if (end.index < 0 && !FindEarlierAacEnd(fmt,video,firstVideo+nearEnd,
			audio,pkt.get(),end)) return false;
		audio.startTime = t.firstPts;
		const int64_t full = (end.index+1)*1024;
		t.length = full - end.discard;
		const int64_t ticks = av_rescale_q_rnd(1,t.unitTimeBase(),tb,AV_ROUND_DOWN);
		if (!end.discard && end.duration > 0 && end.duration < ticks)
		{
			if (!mkv.ExplicitDuration(fmt->streams[audio.ffmpegStreamIndex],end.pts,
					end.pos,end.size,end.duration) ||
				end.pts-t.firstPts > INT64_MAX-end.duration) return false;
			t.length = av_rescale_q(end.pts-t.firstPts+end.duration,tb,{1,t.sampleRate});
		}
		if (t.length <= full-1024 || t.length > full || end.duration > ticks+1) return false;
		audio.sourceSampleFrames = t.length;
	}
	return true;
}
}

bool ProbeMedia(const prUTF16Char *path, MediaProbeInfo *out, std::string *errMsg)
{
	if (out == nullptr)
	{
		return false;
	}
	std::memset(out, 0, sizeof(*out));


	std::string utf8Path;
	Utf16ToUtf8(path, utf8Path);
	if (utf8Path.empty())
	{
		if (errMsg) *errMsg = "empty/invalid path";
		return false;
	}

	ProbeReadBudget budget;
	AVFormatContext *rawFmt = avformat_alloc_context();
	if (!rawFmt) return false;
	rawFmt->interrupt_callback = {ProbeReadBudget::Check,&budget};
	int ret = avformat_open_input(&rawFmt, utf8Path.c_str(), nullptr, nullptr);
	if (ret < 0)
	{
		if (errMsg)
		{
			char buf[256] = {0};
			av_strerror(ret, buf, sizeof(buf));
			*errMsg = std::string("avformat_open_input failed: ") + buf;
		}
		return false;
	}
	AVFormatInputGuard fmt(rawFmt);

	ret = avformat_find_stream_info(fmt.get(), nullptr);
	if (ret < 0)
	{
		if (errMsg)
		{
			char buf[256] = {0};
			av_strerror(ret, buf, sizeof(buf));
			*errMsg = std::string("avformat_find_stream_info failed: ") + buf;
		}
		return false;
	}

	const int vIdx = WebMiereSingleVideoStream(fmt.get());
	if (vIdx < 0)
	{
		if (errMsg) *errMsg = "expected exactly one video stream";
		return false;
	}

	{
		AVStream			*st  = fmt->streams[vIdx];
		AVCodecParameters	*par = st->codecpar;

		out->hasVideo		= true;
		out->videoCodec		= MapCodec(par->codec_id);
		out->width			= par->width;
		out->height			= par->height;
		out->avPixelFormat	= par->format;
		out->hasAlpha = WebMiereHasAlphaMode(st);
		if (out->hasAlpha && out->videoCodec != WEBMIERE_CODEC_VP9)
		{
			if (errMsg) *errMsg = "WebM alpha requires VP9";
			return false;
		}

		if (!IsSupportedVideoCodec(out->videoCodec))
		{
			if (errMsg) *errMsg = "video codec is not VP9 or AV1";
			return false;
		}
		if (!WebMiereIsValidVideoSize(par->width, par->height))
		{
			if (errMsg) *errMsg = "invalid video dimensions";
			return false;
		}

		const bool isSupportedVideo = IsSupportedVideoCodec(out->videoCodec);
		const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get(static_cast<AVPixelFormat>(par->format));
		if (isSupportedVideo && (par->format == AV_PIX_FMT_NONE || desc == nullptr))
		{
			if (errMsg) *errMsg = "unknown pixel format";
			return false;
		}
		if (isSupportedVideo && (desc->flags & AV_PIX_FMT_FLAG_HWACCEL) != 0)
		{
			if (errMsg) *errMsg = "hardware-only pixel format not supported";
			return false;
		}
		if (isSupportedVideo && (desc->flags & AV_PIX_FMT_FLAG_RGB) != 0)
		{
			if (errMsg) *errMsg = "RGB pixel format not supported";
			return false;
		}
		if (isSupportedVideo && (desc->flags & AV_PIX_FMT_FLAG_ALPHA) != 0 &&
			!(out->hasAlpha && par->format == AV_PIX_FMT_YUVA420P))
		{
			if (errMsg) *errMsg = "alpha not supported";
			return false;
		}

		out->isYuv420p8 = (desc != nullptr) &&
						  ((par->format == AV_PIX_FMT_YUV420P) ||
						   (desc->comp[0].depth == 8 &&
						    desc->log2_chroma_w == 1 && desc->log2_chroma_h == 1 &&
						    (desc->flags & AV_PIX_FMT_FLAG_RGB) == 0));
		if (isSupportedVideo && !out->isYuv420p8)
		{
			if (errMsg) *errMsg = "pixel format is not 8-bit 4:2:0";
			return false;
		}

		if (isSupportedVideo && !WebMiereIsStrictBt709(par))
		{
			if (errMsg) *errMsg = "only explicitly tagged BT.709 limited-range video is supported";
			return false;
		}


		AVRational fr = st->avg_frame_rate;
		if (fr.num <= 0 || fr.den <= 0)
		{
			fr = st->r_frame_rate;
		}
		if (fr.num <= 0 || fr.den <= 0)
		{
			fr.num = 60;
			fr.den = 1;
		}
		out->frameRateNum = fr.num;
		out->frameRateDen = fr.den;


		int64_t nb = st->nb_frames;
		if (nb <= 0)
		{
			nb = TrackDuration(fmt.get(),st,av_inv_q(fr));
		}
		out->numFrames = nb;
	}


	for (unsigned int streamIndex = 0; streamIndex < fmt->nb_streams; streamIndex++)
	{
		AVStream			*st  = fmt->streams[streamIndex];
		if (st == nullptr || st->codecpar == nullptr ||
			st->codecpar->codec_type != AVMEDIA_TYPE_AUDIO)
		{
			continue;
		}
		if (out->audioStreamCount >= kWebMiereMaxAudioStreams)
		{
			if (errMsg) *errMsg = "more than 6 audio streams";
			return false;
		}

		AVCodecParameters	*par = st->codecpar;
		MediaProbeInfo::AudioStreamProbeInfo &audio =
			out->audioStreams[out->audioStreamCount];

		audio.ffmpegStreamIndex		= static_cast<int>(streamIndex);
		audio.codec					= MapCodec(par->codec_id);
		audio.sampleRate				= par->sample_rate;
		audio.channels				= par->ch_layout.nb_channels;
		audio.startTime				= st->start_time;
		audio.timeBaseNum			= st->time_base.num;
		audio.timeBaseDen			= st->time_base.den;
		audio.initialPaddingSamples	= par->initial_padding;
		audio.seekPrerollSamples		= par->seek_preroll;

		if (out->audioStreamCount && audio.codec != out->audioStreams[0].codec)
		{
			if (errMsg) *errMsg = "mixed audio codecs are not supported";
			return false;
		}
		if (audio.codec == WEBMIERE_CODEC_AAC)
		{
			if (out->audioStreamCount && audio.sampleRate != out->audioStreams[0].sampleRate)
			{
				if (errMsg) *errMsg = "mixed AAC sample rates are not supported";
				return false;
			}
			if (!SupportedAac(par) || audio.timeBaseNum <= 0 || audio.timeBaseDen <= 0)
			{
				if (errMsg) *errMsg = "requires AAC-LC stereo 44.1 or 48 kHz with 1024 samples per AU";
				return false;
			}
			audio.aac.sampleRate = audio.sampleRate;
			audio.aac.timeBaseNum = audio.timeBaseNum;
			audio.aac.timeBaseDen = audio.timeBaseDen;
			out->audioStreamCount++;
			continue;
		}
		if (audio.codec != WEBMIERE_CODEC_OPUS ||
			par->ch_layout.nb_channels != 2 ||
			par->sample_rate != 48000)
		{
			if (errMsg) *errMsg = "audio stream is not Opus stereo 48kHz";
			return false;
		}

		audio.sourceSampleFrames = TrackDuration(fmt.get(),st,{1,48000});
		if (audio.sourceSampleFrames <= 0 && fmt->duration > 0)
			audio.sourceSampleFrames = av_rescale_q(fmt->duration,AV_TIME_BASE_Q,{1,48000});
		if (audio.sourceSampleFrames < 0)
		{
			audio.sourceSampleFrames = 0;
		}
		out->audioStreamCount++;
	}

	if (out->audioStreamCount && out->audioStreams[0].codec == WEBMIERE_CODEC_AAC)
	{
		budget.io = fmt->pb;
		budget.start = fmt->pb ? fmt->pb->bytes_read : 0;
		const bool valid = ProbeAac(fmt.get(),vIdx,utf8Path.c_str(),*out);
		budget.io = nullptr;
		if (!valid)
		{
			if (errMsg) *errMsg = "unsupported AAC Matroska timeline, index or runtime";
			return false;
		}
	}
	else if (out->numFrames <= 0)
	{
		const AVRational rate{out->frameRateNum,out->frameRateDen};
		if (out->audioStreamCount)
		{
			budget.io = fmt->pb;
			budget.start = fmt->pb ? fmt->pb->bytes_read : 0;
			budget.limit = 64LL*1024*1024;
			out->numFrames = IndexedVideoFrames(fmt.get(),vIdx,utf8Path.c_str(),rate);
			budget.io = nullptr;
		}
		if (out->numFrames <= 0 && fmt->duration > 0)
			out->numFrames = av_rescale_q(fmt->duration,AV_TIME_BASE_Q,av_inv_q(rate));
		if (out->numFrames <= 0) out->numFrames = 1;
	}
	if (out->audioStreamCount > 1)
	{
		const MediaProbeInfo::AudioStreamProbeInfo &primary = out->audioStreams[0];
		if (primary.startTime == AV_NOPTS_VALUE ||
			primary.timeBaseNum <= 0 || primary.timeBaseDen <= 0)
		{
			if (errMsg) *errMsg = "missing audio start timestamp";
			return false;
		}
		const AVRational sampleBase = { 1, primary.sampleRate };
		const AVRational primaryTimeBase = { primary.timeBaseNum, primary.timeBaseDen };
		const int64_t primaryStartSample =
			av_rescale_q(primary.startTime, primaryTimeBase, sampleBase);

		for (int i = 1; i < out->audioStreamCount; i++)
		{
			const MediaProbeInfo::AudioStreamProbeInfo &audio = out->audioStreams[i];
			if (audio.startTime == AV_NOPTS_VALUE ||
				audio.timeBaseNum <= 0 || audio.timeBaseDen <= 0)
			{
				if (errMsg) *errMsg = "missing audio start timestamp";
				return false;
			}
			const AVRational audioTimeBase = { audio.timeBaseNum, audio.timeBaseDen };
			const int64_t audioStartSample =
				av_rescale_q(audio.startTime, audioTimeBase, sampleBase);
			if (audioStartSample != primaryStartSample)
			{
				if (errMsg) *errMsg = "audio streams do not share the same start sample";
				return false;
			}
		}
	}

	return true;
}
