
// Copyright (c) 2026 KawaiiEngine (Sashimiso)
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.



#ifndef WEBMIERE_AUDIO_DECODER_H
#define WEBMIERE_AUDIO_DECODER_H

#include <cstdint>
#include <vector>
#include <mutex>

#include "PrSDKTypes.h"
#include "AacTimeline.h"

struct AVFormatContext;
struct AVCodecContext;
struct AVFrame;
struct AVPacket;
struct SwrContext;

class AudioDecoder
{
public:
	AudioDecoder();
	~AudioDecoder();

	AudioDecoder(const AudioDecoder&) = delete;
	AudioDecoder& operator=(const AudioDecoder&) = delete;


	bool Open(const prUTF16Char *path, int ffmpegAudioStreamIndex, const AacTimeline *aac = nullptr);
	void Close();

	bool IsOpen()     const { return mOpened; }
	int  Channels()   const { return mOutChannels; }
	int  SampleRate() const { return mSampleRate; }
	bool HadReadError() const noexcept { return mLastReadError != 0; }
	int  LastReadError() const noexcept { return mLastReadError; }
	size_t EstimateOpenHostMemoryBytes() const noexcept;


	int64_t ReadSamples(int64_t startSample, int64_t numSamples, float **out, int outChannels);

private:
	bool	ValidateAacStream(const AVFormatContext *fmt) const;
	bool	OpenAacCodec();
	int		PositionAac(int64_t firstIndex);
	int		DecodeAacUnit(int64_t index, bool scan);
	int		EnsureAacUnit(int64_t index);
	int64_t	ReadAac(int64_t start, int64_t count, float **out, int channels);

	bool	SeekToSample(int64_t targetSample);
	bool	PositionOpus(int stream, int64_t seekSample, int64_t targetSample);
	bool	DecodeAppendOneFrame();
	bool	EnsureSwr(const AVFrame *f);
	int64_t	OpusPacketStart(int64_t pts) const;
	int64_t	LeftoverCount() const;


	AVFormatContext	*mFmt;
	AVCodecContext	*mCodecCtx;
	AVFrame			*mFrame;
	AVPacket		*mPacket;
	AVPacket		*mPendingPacket;
	bool			mHasPendingPacket;
	SwrContext		*mSwr;

	// A valid AAC frame stays in mFrame for subsequent partial reads.
	AVFrame		*mAacExtra = nullptr;
	AacTimeline	mAacTimeline{};
	int64_t		mAacIndex = -1;
	bool		mAacPristine = false;


	int	mAudioStream;
	int	mVideoStream;
	int	mSampleRate;
	int	mOutChannels;
	int	mTimeBaseNum;
	int	mTimeBaseDen;
	int64_t	mAudioStartTime;
	int64_t	mFirstPacketPts = 0;
	int64_t	mDecodeFrom = 0;
	bool	mOpusPristine = false;
	int64_t	mInitialPaddingSamples;
	int64_t	mSeekPrerollSamples;


	int	mSwrInFmt;
	int	mSwrInRate;
	int	mSwrInCh;


	std::vector<std::vector<float>>	mLeftover;
	size_t	mFront;
	int64_t	mHeadSample;
	bool	mResync;
	bool	mEof;
	int		mLastReadError;
	bool	mFlushSent;

	bool		mOpened;
	std::mutex	mMutex;
};

#endif
