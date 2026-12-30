// Copyright (c) 2026 KawaiiEngine (Sashimiso)
//
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <cstdint>
#include <cstring>

extern "C" {
#include <libavformat/avformat.h>
}

namespace {
// FFmpeg uses the same demuxer for WebM and Matroska and can synthesize
// missing AAC extradata. Inspect just the native header and index reference.
class MatroskaIndex
{
	struct Element { uint64_t id; int64_t data, end; };
	AVIOContext* io = nullptr;
	int remaining = 4096;
	int64_t cueOffset = -1;

	bool Number(int64_t limit, bool size, uint64_t& value, bool* unknown = nullptr)
	{
		uint8_t bytes[8];
		if (avio_tell(io) >= limit || avio_read(io,bytes,1) != 1 || !bytes[0]) return false;
		int n = 1;
		for (unsigned mask = 128; !(bytes[0] & mask); mask >>= 1) ++n;
		if ((!size && n > 4) || limit - avio_tell(io) < n - 1) return false;
		if (n > 1 && avio_read(io,bytes+1,n-1) != n-1) return false;
		value = size ? (bytes[0] & (255u >> n)) : bytes[0];
		for (int i = 1; i < n; ++i) value = (value<<8) | bytes[i];
		if (unknown) *unknown = value == ((uint64_t(1) << (7*n))-1);
		return true;
	}

	bool Next(int64_t& offset, int64_t limit, Element& e)
	{
		if (--remaining < 0 || io->bytes_read > 2*1024*1024 ||
			avio_seek(io,offset,SEEK_SET) != offset) return false;
		uint64_t size = 0;
		bool unknown = false;
		if (!Number(limit,false,e.id) || !Number(limit,true,size,&unknown)) return false;
		e.data = avio_tell(io);
		if (unknown && e.id != 0x18538067) return false; // Segment
		if (!unknown && size > static_cast<uint64_t>(limit-e.data)) return false;
		e.end = unknown ? limit : e.data + static_cast<int64_t>(size);
		offset = e.end;
		return true;
	}

	bool Uint(const Element& e, uint64_t& value)
	{
		const int64_t length = e.end-e.data;
		if (length <= 0 || length > 8) return false;
		uint8_t bytes[8];
		if (avio_read(io,bytes,static_cast<int>(length)) != length) return false;
		value = 0;
		for (int i = 0; i < length; ++i) value = (value<<8) | bytes[i];
		return true;
	}

	bool Match(const Element& e, const char* s)
	{
		uint8_t bytes[16];
		const int n = static_cast<int>(std::strlen(s));
		return n <= sizeof(bytes) && e.end-e.data == n &&
			avio_read(io,bytes,n) == n && !std::memcmp(bytes,s,n);
	}

	bool Tracks(const Element& tracks, int expected)
	{
		int count = 0;
		for (int64_t at = tracks.data; at < tracks.end; ) {
			Element entry;
			if (!Next(at,tracks.end,entry)) return false;
			if (entry.id != 0xae) continue;
			bool aac = false, config = false;
			uint64_t type = 0;
			for (int64_t p = entry.data; p < entry.end; ) {
				Element field;
				if (!Next(p,entry.end,field)) return false;
				if (field.id == 0x83 && !Uint(field,type)) return false;
				if (field.id == 0x86) aac = Match(field,"A_AAC");
				if (field.id == 0x63a2) config = field.end-field.data >= 2;
			}
			if (type == 2) {
				if (!aac || !config) return false;
				++count;
			}
		}
		return count == expected;
	}

	bool SeekHead(const Element& head, const Element& segment)
	{
		for (int64_t at = head.data; at < head.end; ) {
			Element entry;
			if (!Next(at,head.end,entry)) return false;
			if (entry.id != 0x4dbb) continue;
			uint64_t id = 0, pos = UINT64_MAX;
			for (int64_t p = entry.data; p < entry.end; ) {
				Element field;
				if (!Next(p,entry.end,field)) return false;
				if (field.id == 0x53ab && !Uint(field,id)) return false;
				if (field.id == 0x53ac && !Uint(field,pos)) return false;
			}
			if (id == 0x1c53bb6b && pos < static_cast<uint64_t>(segment.end-segment.data))
				cueOffset = segment.data + static_cast<int64_t>(pos);
		}
		return true;
	}

	// AVPacket::pos points to the Block payload. Require an exact match
	// inside the same BlockGroup as the explicit duration, in either order.
	bool GroupDuration(const Element& group, int64_t pos, int payload, int64_t duration)
	{
		bool found = false;
		uint64_t ticks = 0;
		for (int64_t p = group.data; p < group.end; ) {
			Element child;
			if (!Next(p,group.end,child)) return false;
			if (child.id == 0xa1) {
				uint64_t track = 0;
				uint8_t block[3];
				if (found || child.data != pos || !Number(child.end,true,track) || !track ||
					child.end - avio_tell(io) != int64_t(payload) + 3 ||
					avio_read(io,block,3) != 3 || (block[2] & 6)) return false;
				found = true;
			} else if (child.id == 0x9b) {
				if (ticks || !Uint(child,ticks) || ticks != static_cast<uint64_t>(duration))
					return false;
			}
			if (!found && p >= pos) return false;
		}
		return found && ticks != 0;
	}

public:
	~MatroskaIndex() { avio_closep(&io); }
	bool ExplicitDuration(AVStream* stream, int64_t pts, int64_t pos, int payload, int64_t duration)
	{
		const int64_t limit = avio_size(io);
		if (pos < 4 || payload <= 0 || pos >= limit || duration <= 0) return false;

		// Both orders normally fit in one buffered read, even with 8-byte
		// EBML sizes. Validate the group and its children, never a bare 0x9b.
		uint8_t prefix[64];
		const int n = pos < 64 ? static_cast<int>(pos) : 64;
		if (avio_seek(io,pos-n,SEEK_SET) != pos-n || avio_read(io,prefix,n) != n)
			return false;
		for (int i = n-4; i >= 0; --i) {
			if (prefix[i] != 0xa0) continue;
			int64_t p = pos-n+i;
			Element group;
			if (Next(p,limit,group) && group.id == 0xa0 && group.data < pos &&
				group.end-pos >= payload && GroupDuration(group,pos,payload,duration))
				return true;
		}

		// Large siblings before Block: use the demuxer's existing cluster
		// position. Skip payloads under the same header and I/O budgets.
		const int index = av_index_search_timestamp(stream,pts,AVSEEK_FLAG_BACKWARD);
		if (index < 0) return false;
		const auto* entry = avformat_index_get_entry(stream,index);
		if (!entry || entry->pos < 0 || entry->pos >= pos) return false;
		int64_t at = entry->pos;
		Element cluster;
		if (!Next(at,limit,cluster) || cluster.id != 0x1f43b675 || pos >= cluster.end)
			return false;
		for (int64_t p = cluster.data; p < pos; ) {
			Element group;
			if (!Next(p,cluster.end,group)) return false;
			if (p > pos)
				return group.id == 0xa0 && GroupDuration(group,pos,payload,duration);
		}
		return false;
	}
	// For Opus, require only a native Matroska/WebM index reference.
	// For AAC, additionally verify MKV, track count and codec configuration.
	bool Check(const char* path, int aacTracks = 0)
	{
		const char* ext = std::strrchr(path,'.');
		if ((aacTracks && (!ext || _stricmp(ext,".mkv"))) ||
			avio_open(&io,path,AVIO_FLAG_READ) < 0) return false;
		const int64_t length = avio_size(io);
		int64_t at = 0;
		Element header, segment;
		if (length <= 0 || !Next(at,length,header) || header.id != 0x1a45dfa3) return false;
		bool docType = false;
		for (int64_t p = header.data; p < header.end; ) {
			Element field;
			if (!Next(p,header.end,field)) return false;
			if (field.id == 0x4282)
				docType = Match(field,"matroska") || (!aacTracks && Match(field,"webm"));
		}
		if (!docType) return false;
		do {
			if (!Next(at,length,segment)) return false;
		} while (segment.id == 0xec);
		if (segment.id != 0x18538067) return false;
		bool validTracks = false;
		for (int64_t p = segment.data; p < segment.end; ) {
			Element child;
			if (!Next(p,segment.end,child)) return false;
			if (child.id == 0x1f43b675) break; // Never walk the clusters.
			if (child.id == 0x114d9b74 && !SeekHead(child,segment)) return false;
			if (child.id == 0x1654ae6b) validTracks = !aacTracks || Tracks(child,aacTracks);
			if (child.id == 0x1c53bb6b) return validTracks && child.end > child.data;
			if (validTracks && cueOffset >= 0) break;
		}
		Element cues;
		// Without Cues, libavformat may build the seek index by scanning to EOF.
		return validTracks && cueOffset >= 0 && Next(cueOffset,segment.end,cues) &&
			cues.id == 0x1c53bb6b && cues.end > cues.data;
	}
};
}
