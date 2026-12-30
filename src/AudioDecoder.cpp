
// Copyright (c) 2026 KawaiiEngine (Sashimiso)
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.



#define __STDC_CONSTANT_MACROS

#include "AudioDecoder.h"
#include "WebMiereColorPolicy.h"

#include <windows.h>
#include <algorithm>
#include <string>
#include <cstring>

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/dict.h>
#include <libavutil/frame.h>
#include <libavutil/intreadwrite.h>
#include <libavutil/mathematics.h>
#include <libavutil/samplefmt.h>
#include <libavutil/channel_layout.h>
#include <libswresample/swresample.h>
}


static std::string Utf16ToUtf8(const prUTF16Char *src)
{
	if (src == nullptr)
	{
		return std::string();
	}
	const wchar_t *w = reinterpret_cast<const wchar_t*>(src);
	int needed = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
	if (needed <= 1)
	{
		return std::string();
	}
	std::string out(static_cast<size_t>(needed), '\0');
	int written = WideCharToMultiByte(CP_UTF8, 0, w, -1, &out[0], needed, nullptr, nullptr);
	if (written <= 1)
	{
		return std::string();
	}
	out.resize(static_cast<size_t>(written - 1));
	return out;
}


AudioDecoder::AudioDecoder()
	: mFmt(nullptr)
	, mCodecCtx(nullptr)
	, mFrame(nullptr)
	, mPacket(nullptr)
	, mPendingPacket(nullptr)
	, mHasPendingPacket(false)
	, mSwr(nullptr)
	, mAudioStream(-1)
	, mVideoStream(-1)
	, mSampleRate(48000)
	, mOutChannels(2)
	, mTimeBaseNum(1)
	, mTimeBaseDen(48000)
	, mAudioStartTime(0)
	, mInitialPaddingSamples(0)
	, mSeekPrerollSamples(0)
	, mSwrInFmt(-1)
	, mSwrInRate(0)
	, mSwrInCh(0)
	, mFront(0)
	, mHeadSample(-1)
	, mResync(true)
	, mEof(false)
	, mLastReadError(0)
	, mFlushSent(false)
	, mOpened(false)
{
}

AudioDecoder::~AudioDecoder()
{
	Close();
}


void AudioDecoder::Close()
{
	if (mSwr)
	{
		swr_free(&mSwr);
	}
	if (mPacket)
	{
		av_packet_free(&mPacket);
	}
	if (mPendingPacket)
	{
		av_packet_free(&mPendingPacket);
	}
	mHasPendingPacket = false;
	if (mFrame)
	{
		av_frame_free(&mFrame);
	}
	if (mAacExtra)
	{
		av_frame_free(&mAacExtra);
	}
	mAacTimeline = {};
	mAacIndex = -1;
	mAacPristine = false;
	if (mCodecCtx)
	{
		avcodec_free_context(&mCodecCtx);
	}
	if (mFmt)
	{
		avformat_close_input(&mFmt);
	}

	mLeftover.clear();
	mOpusPristine = false;
	mAudioStream	= -1;
	mVideoStream	= -1;
	mFront			= 0;
	mHeadSample		= -1;
	mInitialPaddingSamples = 0;
	mSeekPrerollSamples = 0;
	mResync			= true;
	mEof			= false;
	mLastReadError	= 0;
	mFlushSent		= false;
	mSwrInFmt		= -1;
	mSwrInRate		= 0;
	mSwrInCh		= 0;
	mOpened			= false;
}


bool AudioDecoder::Open(const prUTF16Char *path, int ffmpegAudioStreamIndex, const AacTimeline *aac)
{
	Close();

	std::string utf8 = Utf16ToUtf8(path);
	if (utf8.empty())
	{
		return false;
	}

	if (avformat_open_input(&mFmt, utf8.c_str(), nullptr, nullptr) < 0)
	{
		Close();
		return false;
	}
	if (avformat_find_stream_info(mFmt, nullptr) < 0)
	{
		Close();
		return false;
	}

	if (ffmpegAudioStreamIndex < 0 ||
		static_cast<unsigned int>(ffmpegAudioStreamIndex) >= mFmt->nb_streams)
	{
		Close();
		return false;
	}

	mAudioStream = ffmpegAudioStreamIndex;
	mVideoStream = WebMiereSingleVideoStream(mFmt);
	AVStream *st = mFmt->streams[mAudioStream];
	if (mVideoStream < 0 || st == nullptr || st->codecpar == nullptr ||
		st->codecpar->codec_type != AVMEDIA_TYPE_AUDIO)
	{
		Close();
		return false;
	}


	if (aac != nullptr)
	{
		mAacTimeline = *aac;
		int64_t first = 0;
		if (aac->length <= 0 || !ValidateAacStream(mFmt) ||
			!AacPacketIndex(*aac, aac->firstPacketPts, first) ||
			(first != -1 && (first != 0 || aac->firstPacketPts != aac->firstPts)) ||
			!OpenAacCodec())
		{
			Close();
			return false;
		}

		mFrame = av_frame_alloc();
		mAacExtra = av_frame_alloc();
		mPacket = av_packet_alloc();
		if (!mFrame || !mAacExtra || !mPacket)
		{
			Close();
			return false;
		}
		mSampleRate = aac->sampleRate;
		mOutChannels = 2;
		mAacPristine = true;
		mOpened = true;
		return true;
	}

	if (st->codecpar->codec_id != AV_CODEC_ID_OPUS)
	{
		Close();
		return false;
	}

	if (st->codecpar->ch_layout.nb_channels != 2)
	{
		Close();
		return false;
	}

	if (st->codecpar->sample_rate != 48000 || st->time_base.num <= 0 || st->time_base.den <= 0)
	{
		Close();
		return false;
	}

	const AVCodec *dec = avcodec_find_decoder(st->codecpar->codec_id);
	if (dec == nullptr)
	{
		Close();
		return false;
	}

	mCodecCtx = avcodec_alloc_context3(dec);
	if (mCodecCtx == nullptr)
	{
		Close();
		return false;
	}
	if (avcodec_parameters_to_context(mCodecCtx, st->codecpar) < 0)
	{
		Close();
		return false;
	}
	// A fresh Opus decoder would otherwise consume its delay even when
	// opened several hours into the stream. Keep raw packet boundaries.
	mCodecCtx->pkt_timebase = st->time_base;
	mCodecCtx->flags2 |= AV_CODEC_FLAG2_SKIP_MANUAL;
	if (avcodec_open2(mCodecCtx, dec, nullptr) < 0)
	{
		Close();
		return false;
	}

	mSampleRate  = st->codecpar->sample_rate;
	if (mSampleRate <= 0)
	{
		mSampleRate = 48000;
	}
	mOutChannels = 2;
	mTimeBaseNum = st->time_base.num;
	mTimeBaseDen = st->time_base.den;
	const int64_t rawStartTime = (st->start_time == AV_NOPTS_VALUE) ? 0 : st->start_time;
	mAudioStartTime = rawStartTime;
	// FFmpeg's Matroska demuxer adds CodecDelay (rounded to ticks) to
	// stream start_time. Undo that step before measuring packet distances.
	const int delay = (std::max)(0, st->codecpar->initial_padding);
	const int64_t ticks = av_rescale_q(delay, AVRational{1, 48000}, st->time_base);
	if (ticks < 0 || rawStartTime <= INT64_MIN + ticks)
	{
		Close();
		return false;
	}
	mFirstPacketPts = rawStartTime - ticks;
	mInitialPaddingSamples = delay ? delay : (std::max)(0, mCodecCtx->delay);
	// Near a cue, the nominal 80 ms can leave appreciable differences in
	// predictive state. Warm up locally, with the same bound at any hour.
	constexpr int kWarmup = 48000 * 7 / 10;
	mSeekPrerollSamples = std::clamp(st->codecpar->seek_preroll, kWarmup, mSampleRate);

	mFrame         = av_frame_alloc();
	mPacket        = av_packet_alloc();
	mPendingPacket = av_packet_alloc();
	mHasPendingPacket = false;
	if (mFrame == nullptr || mPacket == nullptr || mPendingPacket == nullptr)
	{
		Close();
		return false;
	}

	mLeftover.assign(static_cast<size_t>(mOutChannels), std::vector<float>());
	mOpusPristine = true;
	mFront		= 0;
	mHeadSample	= -1;
	mResync		= true;
	mEof		= false;
	mLastReadError = 0;
	mFlushSent	= false;
	mOpened		= true;

	return true;
}


size_t AudioDecoder::EstimateOpenHostMemoryBytes() const noexcept
{
	if (!mOpened)
	{
		return 0;
	}

	// Host-side demuxer/index, decoder context, and stereo float32 working buffers.
	size_t bytes = 512 * 1024;
	if (mFmt != nullptr && mAudioStream >= 0 &&
		static_cast<unsigned int>(mAudioStream) < mFmt->nb_streams)
	{
		const int indexEntries = avformat_index_get_entries_count(mFmt->streams[mAudioStream]);
		if (indexEntries > 0)
		{
			bytes += static_cast<size_t>(indexEntries) * 32;
		}
	}
	const size_t sr = static_cast<size_t>(mSampleRate > 0 ? mSampleRate : 48000);
	const size_t ch = static_cast<size_t>(mOutChannels > 0 ? mOutChannels : 2);
	bytes += sr * ch * sizeof(float);
	return bytes;
}


namespace {
constexpr int64_t kAacSamples = 1024;
constexpr int64_t kAacPreroll = 2;
}

bool AudioDecoder::ValidateAacStream(const AVFormatContext *fmt) const
{
	if (!fmt || static_cast<unsigned>(mAudioStream) >= fmt->nb_streams ||
		static_cast<unsigned>(mVideoStream) >= fmt->nb_streams ||
		WebMiereSingleVideoStream(fmt) != mVideoStream)
		return false;
	const AVStream *audio = fmt->streams[mAudioStream];
	const AVStream *video = fmt->streams[mVideoStream];
	const AVCodecParameters *par = audio ? audio->codecpar : nullptr;
	return SupportedAac(par) && par->sample_rate == mAacTimeline.sampleRate &&
		audio->time_base.num > 0 && audio->time_base.den > 0 &&
		audio->time_base.num == mAacTimeline.timeBaseNum &&
		audio->time_base.den == mAacTimeline.timeBaseDen &&
		video && video->codecpar && video->codecpar->codec_type == AVMEDIA_TYPE_VIDEO &&
		video->time_base.num > 0 && video->time_base.den > 0;
}

bool AudioDecoder::OpenAacCodec()
{
	const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_AAC);
	if (!codec)
		return false;
	avcodec_free_context(&mCodecCtx);
	mCodecCtx = avcodec_alloc_context3(codec);
	const AVStream *st = mFmt->streams[mAudioStream];
	if (!mCodecCtx || avcodec_parameters_to_context(mCodecCtx, st->codecpar) < 0)
		return false;
	mCodecCtx->pkt_timebase = st->time_base;

	// A stock decoder leaves the option in the dictionary. Never silently
	// use a different noise sequence for scrubbing and conforming.
	AVDictionary *options = nullptr;
	int result = av_dict_set(&options, "webmiere_pns_pts", "1", 0);
	if (result >= 0)
		result = avcodec_open2(mCodecCtx, codec, &options);
	const bool consumed = av_dict_count(options) == 0;
	av_dict_free(&options);
	return result >= 0 && consumed;
}

int AudioDecoder::PositionAac(int64_t firstIndex)
{
	// A cue at timestamp zero can skip the negative-PTS priming packet.
	// Always use natural input order to reconstruct the head of the clip.
	if (firstIndex <= 0)
	{
		if (mAacPristine)
			return 0;
		AVFormatContext *fresh = nullptr;
		int result = avformat_open_input(&fresh, mFmt->url, nullptr, nullptr);
		if (result >= 0)
			result = avformat_find_stream_info(fresh, nullptr);
		if (result < 0 || !ValidateAacStream(fresh))
		{
			avformat_close_input(&fresh);
			return result < 0 ? result : AVERROR_INVALIDDATA;
		}
		avformat_close_input(&mFmt);
		mFmt = fresh;
		return 0;
	}

	// Land slightly before the two required AUs. Discard packets up to
	// the exact grid position, without decoding an entire GOP of audio.
	const AVRational videoBase = mFmt->streams[mVideoStream]->time_base;
	const AVRational audioBase = mFmt->streams[mAudioStream]->time_base;
	const int64_t origin = av_rescale_q(mAacTimeline.firstPts, audioBase, videoBase);
	const int64_t lead = firstIndex > 12 ? firstIndex - 12 : 0;
	const int64_t offset = av_rescale_q(lead, mAacTimeline.unitTimeBase(), videoBase);
	if (origin == AV_NOPTS_VALUE || offset < 0 || origin > INT64_MAX - offset)
		return AVERROR_INVALIDDATA;
	return av_seek_frame(mFmt, mVideoStream, origin + offset, AVSEEK_FLAG_BACKWARD);
}

int AudioDecoder::DecodeAacUnit(int64_t index, bool scan)
{
	// A Cue can be arbitrarily far from the requested AU. The first packet
	// establishes the distance. Every skipped AU must then advance exactly
	// one position, so the target itself bounds the scan even on long GOPs.
	int64_t expected = scan ? -2 : index;
	for (;;)
	{
		int result;
		do
		{
			av_packet_unref(mPacket);
			result = av_read_frame(mFmt, mPacket);
			if (result < 0)
				return result;
		} while (mPacket->stream_index != mAudioStream);

		int64_t packetIndex = 0;
		if (!AacPacketIndex(mAacTimeline, mPacket->pts, packetIndex) ||
			packetIndex > index || (expected != -2 && packetIndex != expected))
			return AVERROR_INVALIDDATA;
		if (mPacket->size <= 0 || (mPacket->flags & AV_PKT_FLAG_CORRUPT) ||
			av_packet_get_side_data(mPacket, AV_PKT_DATA_NEW_EXTRADATA, nullptr) ||
			av_packet_get_side_data(mPacket, AV_PKT_DATA_PARAM_CHANGE, nullptr))
			return AVERROR_INVALIDDATA;
		if (packetIndex < index)
		{
			expected = packetIndex + 1;
			continue;
		}
		if ((index == -1 && mPacket->pts != mAacTimeline.firstPacketPts) ||
			(index == 0 && mPacket->pts != mAacTimeline.firstPts))
			return AVERROR_INVALIDDATA;

		// The accepted format carries exactly one raw AAC-LC AU per block.
		// FFmpeg applies any priming/terminal skip metadata once.
		result = avcodec_send_packet(mCodecCtx, mPacket);
		av_packet_unref(mPacket);
		if (result < 0)
			return result;
		result = avcodec_receive_frame(mCodecCtx, mFrame);
		// A fresh AAC context can consume one frame of initial_padding even
		// when started midstream. Only the first discarded pre-roll AU can
		// be empty here. Never allow a missing requested or adjacent AU.
		if (result == AVERROR(EAGAIN) &&
			(index == -1 || (scan && index > 0 && mCodecCtx->initial_padding == kAacSamples)))
			return 0;
		if (result < 0)
			return result;
		if (mFrame->format != AV_SAMPLE_FMT_FLTP || mFrame->sample_rate != mSampleRate ||
			mFrame->ch_layout.nb_channels != 2 ||
			av_channel_layout_channel_from_index(&mFrame->ch_layout, 0) != AV_CHAN_FRONT_LEFT ||
			av_channel_layout_channel_from_index(&mFrame->ch_layout, 1) != AV_CHAN_FRONT_RIGHT ||
			mCodecCtx->profile != AV_PROFILE_AAC_LOW || mFrame->decode_error_flags ||
			(mFrame->flags & AV_FRAME_FLAG_CORRUPT) || !mFrame->data[0] || !mFrame->data[1] ||
			mFrame->nb_samples <= 0 || mFrame->nb_samples > kAacSamples)
			return AVERROR_INVALIDDATA;
		if (index >= 0 && mFrame->nb_samples < kAacSamples &&
			mAacTimeline.length - index * kAacSamples != mFrame->nb_samples)
			return AVERROR_INVALIDDATA;
		result = avcodec_receive_frame(mCodecCtx, mAacExtra);
		if (result != AVERROR(EAGAIN))
			return result < 0 ? result : AVERROR_INVALIDDATA;
		return 0;
	}
}

int AudioDecoder::EnsureAacUnit(int64_t index)
{
	if (index == mAacIndex)
		return 0;

	const bool adjacent = mAacIndex >= 0 && index == mAacIndex + 1;
	mAacIndex = -1;
	int64_t first = index;
	if (!adjacent)
	{
		if (index > kAacPreroll)
			first = index - kAacPreroll;
		else if (!AacPacketIndex(mAacTimeline, mAacTimeline.firstPacketPts, first))
			return AVERROR_INVALIDDATA;
		const int result = PositionAac(first);
		if (result < 0)
		{
			mAacPristine = false;
			return result;
		}
		// Start every discontinuity with the same window and PNS state.
		if (!mAacPristine && !OpenAacCodec())
			return AVERROR_EXTERNAL;
		mAacPristine = false;
	}
	for (int64_t i = first; i <= index; ++i)
	{
		const int result = DecodeAacUnit(i, !adjacent && i == first && first > 0);
		if (result < 0)
			return result;
	}
	mAacIndex = index;
	return 0;
}

int64_t AudioDecoder::ReadAac(int64_t start, int64_t count, float **out, int channels)
{
	if (start >= mAacTimeline.length)
		return 0;
	const int64_t remaining = mAacTimeline.length - start;
	if (count > remaining)
		count = remaining;
	int64_t delivered = 0;
	while (delivered < count)
	{
		const int64_t sample = start + delivered;
		const int result = EnsureAacUnit(sample / kAacSamples);
		if (result < 0)
		{
			mLastReadError = result;
			break;
		}
		const int64_t offset = sample % kAacSamples;
		const int64_t available = mFrame->nb_samples - offset;
		const int64_t n = available < count - delivered ? available : count - delivered;
		if (n <= 0)
		{
			mLastReadError = AVERROR_INVALIDDATA;
			break;
		}
		for (int ch = 0; ch < channels; ++ch)
		{
			if (out[ch])
				std::memcpy(out[ch] + delivered,
					reinterpret_cast<const float*>(mFrame->data[ch]) + offset,
					static_cast<size_t>(n) * sizeof(float));
		}
		delivered += n;
	}
	return delivered;
}


int64_t AudioDecoder::OpusPacketStart(int64_t pts) const
{
	// Opus packets contain a whole number of 2.5 ms units, even when
	// duration changes. Round the distance from the first coded packet
	// once, then subtract the exact pre-skip in samples. A negative start
	// is real priming audio and may span more than one decoded frame.
	if (pts == AV_NOPTS_VALUE || pts < mFirstPacketPts ||
		(mFirstPacketPts < 0 && pts > INT64_MAX + mFirstPacketPts))
		return AV_NOPTS_VALUE;
	constexpr int64_t quantum = 120;
	const AVRational tb{mTimeBaseNum, mTimeBaseDen};
	const int64_t units = av_rescale_q(pts - mFirstPacketPts, tb, AVRational{1, 400});
	if (units < 0 || units > INT64_MAX / quantum)
		return AV_NOPTS_VALUE;
	return units * quantum - mInitialPaddingSamples;
}

int64_t AudioDecoder::LeftoverCount() const
{
	if (mLeftover.empty())
	{
		return 0;
	}
	const int64_t total = static_cast<int64_t>(mLeftover[0].size());
	const int64_t front = static_cast<int64_t>(mFront);
	return (total > front) ? (total - front) : 0;
}

bool AudioDecoder::EnsureSwr(const AVFrame *f)
{
	const int inFmt  = f->format;
	const int inRate = f->sample_rate;
	const int inCh   = f->ch_layout.nb_channels;

	if (mSwr != nullptr && inFmt == mSwrInFmt && inRate == mSwrInRate && inCh == mSwrInCh)
	{
		return true;
	}

	if (mSwr)
	{
		swr_free(&mSwr);
	}

	AVChannelLayout outLayout;
	av_channel_layout_default(&outLayout, mOutChannels);

	int ret = swr_alloc_set_opts2(
		&mSwr,
		&outLayout, AV_SAMPLE_FMT_FLTP, mSampleRate,
		const_cast<AVChannelLayout*>(&f->ch_layout),
		static_cast<AVSampleFormat>(inFmt), inRate,
		0, nullptr);

	av_channel_layout_uninit(&outLayout);

	if (ret < 0 || mSwr == nullptr)
	{
		return false;
	}
	if (swr_init(mSwr) < 0)
	{
		swr_free(&mSwr);
		return false;
	}

	mSwrInFmt  = inFmt;
	mSwrInRate = inRate;
	mSwrInCh   = inCh;
	return true;
}


bool AudioDecoder::DecodeAppendOneFrame()
{
	for (;;)
	{
		int ret = avcodec_receive_frame(mCodecCtx, mFrame);
		if (ret == 0)
		{

			if (mResync)
			{
				const int64_t pts = mFrame->pts != AV_NOPTS_VALUE
					? mFrame->pts : mFrame->best_effort_timestamp;
				mHeadSample = OpusPacketStart(pts);
				if (mHeadSample == AV_NOPTS_VALUE)
				{
					mLastReadError = AVERROR_INVALIDDATA;
					return false;
				}
				mResync = false;
			}

			// Manual skip also exposes Matroska DiscardPadding. The leading
			// skip is already represented by the signed sample position.
			const auto *trim = av_frame_get_side_data(mFrame, AV_FRAME_DATA_SKIP_SAMPLES);
			const int samples = mFrame->nb_samples;
			if ((trim && trim->size < 10) || samples <= 0 ||
				mFrame->sample_rate != mSampleRate || mFrame->ch_layout.nb_channels != mOutChannels)
			{
				mLastReadError = AVERROR_INVALIDDATA;
				return false;
			}
			const uint32_t discard = trim ? AV_RL32(trim->data + 4) : 0;
			if (discard > static_cast<uint32_t>(samples))
			{
				mLastReadError = AVERROR_INVALIDDATA;
				return false;
			}
			const int keep = samples - static_cast<int>(discard);
			if (!keep)
				continue;

			// Only called with the old block exhausted. Reuse one planar
			// buffer and avoid copying the previous preroll on every frame.
			mFront = 0;
			uint8_t *planes[2]{};
			for (int ch = 0; ch < mOutChannels; ++ch)
			{
				mLeftover[ch].resize(keep);
				planes[ch] = reinterpret_cast<uint8_t*>(mLeftover[ch].data());
			}
			if (mFrame->format == AV_SAMPLE_FMT_FLTP)
			{
				for (int ch = 0; ch < mOutChannels; ++ch)
					std::memcpy(planes[ch], mFrame->extended_data[ch], keep * sizeof(float));
			}
			else if (!EnsureSwr(mFrame) ||
				swr_convert(mSwr, planes, keep, mFrame->extended_data, keep) != keep)
			{
				mLastReadError = AVERROR_EXTERNAL;
				mResync = true;
				return false;
			}
			return true;
		}
		if (ret == AVERROR_EOF)
		{
			mEof = true;
			return false;
		}
		if (ret != AVERROR(EAGAIN))
		{
			mLastReadError = ret;
			return false;
		}


		if (mHasPendingPacket)
		{
			int sret = avcodec_send_packet(mCodecCtx, mPendingPacket);
			if (sret != AVERROR(EAGAIN))
			{
				av_packet_unref(mPendingPacket);
				mHasPendingPacket = false;
				if (sret < 0)
				{
					mLastReadError = sret;
					return false;
				}
			}
			continue;
		}

		if (mFlushSent)
		{
			mEof = true;
			return false;
		}

		int rd = av_read_frame(mFmt, mPacket);
		if (rd == AVERROR_EOF)
		{
			const int sret = avcodec_send_packet(mCodecCtx, nullptr);
			if (sret == 0 || sret == AVERROR_EOF)
			{
				mFlushSent = true;
			}
			else if (sret != AVERROR(EAGAIN))
			{
				mLastReadError = sret;
				return false;
			}
			continue;
		}
		if (rd < 0)
		{
			mLastReadError = rd;
			return false;
		}
		if (mPacket->stream_index == mAudioStream)
		{
			// Skip compressed packets between a video cue and the preroll.
			// Keep one maximum-length packet in front of the warm-up.
			if (mResync && mDecodeFrom > 0)
			{
				const int64_t sample = OpusPacketStart(mPacket->pts);
				if (sample != AV_NOPTS_VALUE && sample < mDecodeFrom)
				{
					av_packet_unref(mPacket);
					continue;
				}
			}
			int sret = avcodec_send_packet(mCodecCtx, mPacket);
			if (sret == AVERROR(EAGAIN))
			{
				av_packet_move_ref(mPendingPacket, mPacket);
				mHasPendingPacket = true;
				continue;
			}
			if (sret < 0)
			{
				mLastReadError = sret;
				av_packet_unref(mPacket);
				return false;
			}
		}
		av_packet_unref(mPacket);
	}
}


bool AudioDecoder::SeekToSample(int64_t targetSample)
{
	if (targetSample > INT64_MAX - mInitialPaddingSamples)
	{
		mLastReadError = AVERROR(EINVAL);
		return false;
	}

	// A video cue is normally much cheaper than building an audio index.
	// Use the same resync and exact sample discard for both seek paths.
	int64_t lead = mSeekPrerollSamples;
	if (targetSample > lead && mVideoStream >= 0 &&
		PositionOpus(mVideoStream, targetSample - lead, targetSample))
		return true;

	for (int attempt = 0; attempt < 2; ++attempt)
	{
		const int64_t seekSample = targetSample > lead ? targetSample - lead : 0;
		if (PositionOpus(mAudioStream, seekSample, targetSample))
			return true;
		if (!seekSample || mEof || mLastReadError != AVERROR_INVALIDDATA)
			break;
		lead *= 2;
	}
	mResync = true;
	return false;
}

bool AudioDecoder::PositionOpus(int stream, int64_t seekSample, int64_t targetSample)
{
	const AVStream *st = mFmt->streams[stream];
	if (!st || st->time_base.num <= 0 || st->time_base.den <= 0)
	{
		mLastReadError = AVERROR_INVALIDDATA;
		return false;
	}
	const AVRational audioBase{mTimeBaseNum, mTimeBaseDen};
	const int64_t origin = av_rescale_q(mAudioStartTime, audioBase, st->time_base);
	const int64_t offset = av_rescale_q(seekSample, AVRational{1, 48000}, st->time_base);
	if (origin == AV_NOPTS_VALUE || offset < 0 || origin > INT64_MAX - offset)
	{
		mLastReadError = AVERROR_INVALIDDATA;
		return false;
	}
	const bool naturalHead = mOpusPristine && !seekSample;
	mOpusPristine = false;
	mLastReadError = 0;
	mEof = false;
	mResync = true;
	if (!naturalHead)
	{
		const int64_t ts = stream == mAudioStream && !seekSample ? mFirstPacketPts : origin + offset;
		const int result = av_seek_frame(mFmt, stream, ts, AVSEEK_FLAG_BACKWARD);
		if (result < 0)
		{
			mLastReadError = result;
			return false;
		}
		avcodec_flush_buffers(mCodecCtx);
	}
	av_packet_unref(mPendingPacket);
	mHasPendingPacket = false;
	for (auto &plane : mLeftover)
		plane.clear();
	mFront = 0;
	mFlushSent = false;
	mDecodeFrom = seekSample - 5760; // Max Opus packet, 120 ms at 48 kHz.
	if (!DecodeAppendOneFrame())
		return false;
	if (mHeadSample > targetSample)
	{
		mLastReadError = AVERROR_INVALIDDATA;
		return false;
	}

	while (mHeadSample < targetSample)
	{
		if (!LeftoverCount() && !DecodeAppendOneFrame())
			return false;
		const int64_t drop = (std::min)(LeftoverCount(), targetSample - mHeadSample);
		mFront += static_cast<size_t>(drop);
		mHeadSample += drop;
	}
	return true;
}

int64_t AudioDecoder::ReadSamples(int64_t startSample, int64_t numSamples, float **out, int outChannels)
{
	std::lock_guard<std::mutex> lock(mMutex);
	mLastReadError = 0;

	if (out == nullptr || numSamples <= 0)
	{
		return 0;
	}
	if (static_cast<uint64_t>(numSamples) > SIZE_MAX / sizeof(float))
	{
		mLastReadError = AVERROR(EINVAL);
		return 0;
	}
	if (startSample < 0)
	{
		startSample = 0;
	}

	int fillCh = (outChannels < mOutChannels) ? outChannels : mOutChannels;


	for (int ch = 0; ch < outChannels; ch++)
	{
		if (out[ch] != nullptr)
		{
			std::memset(out[ch], 0, static_cast<size_t>(numSamples) * sizeof(float));
		}
	}

	if (!mOpened)
	{
		return 0;
	}

	if (mAacExtra)
	{
		return ReadAac(startSample, numSamples, out, fillCh);
	}

	if (mResync || mHeadSample != startSample)
	{
		if (!SeekToSample(startSample))
		{
			return 0;
		}
	}

	int64_t delivered = 0;
	while (delivered < numSamples)
	{
		if (LeftoverCount() == 0)
		{
			if (!DecodeAppendOneFrame())
			{
				break;
			}
			continue;
		}

		const int64_t avail = LeftoverCount();
		int64_t n = numSamples - delivered;
		if (n > avail)
		{
			n = avail;
		}

		for (int ch = 0; ch < fillCh; ch++)
		{
			if (out[ch] != nullptr)
			{
				const float *src = mLeftover[ch].data() + mFront;
				std::memcpy(out[ch] + delivered, src, static_cast<size_t>(n) * sizeof(float));
			}
		}

		mFront      += static_cast<size_t>(n);
		mHeadSample += n;
		delivered   += n;
	}

	return delivered;
}
