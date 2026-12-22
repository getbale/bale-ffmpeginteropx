//*****************************************************************************
//
//	Copyright 2015 Microsoft Corporation
//
//	Licensed under the Apache License, Version 2.0 (the "License");
//	you may not use this file except in compliance with the License.
//	You may obtain a copy of the License at
//
//	http ://www.apache.org/licenses/LICENSE-2.0
//
//	Unless required by applicable law or agreed to in writing, software
//	distributed under the License is distributed on an "AS IS" BASIS,
//	WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
//	See the License for the specific language governing permissions and
//	limitations under the License.
//
//*****************************************************************************

#pragma once

#include <agents.h>
#include <deque>
#include <functional>

#include "MediaSourceConfig.h"
#include "MediaSampleProvider.h"

using namespace Concurrency;

class StreamBuffer;
class BaleDemuxPackets;
class PacketReader;

class FFmpegReader
{
public:
    FFmpegReader(AVFormatContext* avFormatCtx, std::vector<std::shared_ptr<MediaSampleProvider>>* sampleProviders, MediaSourceConfig config);
    virtual ~FFmpegReader();

    int ReadPacket();
    // shouldStop (optional): checked before each packet; when it returns true the read stops with
    // AVERROR_EXIT. Without it, the read runs until the buffer has a packet or the input ends.
    int ReadPacketForStream(StreamBuffer* buffer, const std::function<bool()>& shouldStop = nullptr);
    void Start();
    void Stop();
    void Flush();
    HRESULT Seek(TimeSpan position, TimeSpan& actualPosition, TimeSpan currentPosition, bool allowFastSeek, std::shared_ptr<MediaSampleProvider> videoStream, std::shared_ptr<MediaSampleProvider> audioStream, bool fastSeekBackwardOnly = false);
    // Bale: packet-level bale_demux shadow (BaleDemuxPackets.h); set under demuxMutex, nullptr detaches.
    void SetBaleDemuxTap(std::shared_ptr<BaleDemuxPackets> tap);
    // Read and seek through this instead of libavformat (PacketReader.h); set before the first read, never changed.
    void SetPacketReader(std::shared_ptr<PacketReader> reader);
    // Reads packets ahead without handing them to a stream, for a decision at open that needs the first packets
    // (the reads after it return them first, in order; a seek drops them). `look` sees each one and returns true
    // once it has seen enough. 0 then, AVERROR(EAGAIN) after maxPackets packets or maxBytes bytes, or the read's
    // error. The packets read so far are kept in every case.
    int PeekPackets(const std::function<bool(const AVPacket*)>& look, int maxPackets, int64_t maxBytes);

private:

    bool TrySeekBuffered(TimeSpan position, TimeSpan& actualPosition, bool fastSeek, bool isForwardSeek, std::shared_ptr<MediaSampleProvider> videoStream, std::shared_ptr<MediaSampleProvider> audioStream);
    HRESULT SeekFast(TimeSpan position, TimeSpan& actualPosition, TimeSpan currentPosition, std::shared_ptr<MediaSampleProvider> videoStream, std::shared_ptr<MediaSampleProvider> audioStream);
    void OnTimer(int value);
    void ReadDataLoop();
    void FlushCodecs();
    void FlushCodecsAndBuffers();
    bool CheckNeedsSleep(bool wasSleeping);
    int ReadFrame(AVPacket* avPacket);
    void WaitInterrupted();
    int SeekFrame(int streamIndex, int64_t timestamp, int flags);
    int SeekFile(int streamIndex, int64_t min, int64_t timestamp, int64_t max, int flags);
    void DropPeekedPackets();

    AVFormatContext* avFormatCtx;
    std::vector<std::shared_ptr<MediaSampleProvider>>* sampleProviders{ nullptr };
    MediaSourceConfig config;
    std::shared_ptr<MediaSampleProvider> lastStream{ nullptr };
    std::shared_ptr<MediaSampleProvider> fullStream{ nullptr };

    std::recursive_mutex mutex;
    // Bale: serializes av_read_frame and packet queueing. With decode-ahead, the video worker and
    // the MediaStreamSource thread may both pull packets. Lock order: demuxMutex, then mutex.
    std::recursive_mutex demuxMutex;
    bool isActive = false;
    bool isSleeping = false;
    bool isEof = false;
    unsigned int errorCount = 0;
    int forceReadStream = 0;
    int readResult = 0;
    task<void> readTask;
    task_completion_event<void> waitStreamEvent;
    call<int>* sleepTimerTarget = NULL;
    timer<int>* sleepTimer = NULL;

    bool isLastSeekForward = false;
    // Fast seeks of the current Seek call may only land on a keyframe at or before the target.
    bool seekBackwardOnly = false;
    TimeSpan lastSeekStart { 0 };
    TimeSpan lastSeekActual { 0 };
    // Bale: under demuxMutex. Sees every packet av_read_frame returns and every demuxer seek.
    std::shared_ptr<BaleDemuxPackets> baleDemuxTap;
    // When set, avFormatCtx has no demuxer, so libavformat must not read or seek it.
    std::shared_ptr<PacketReader> packetReader;
    // PeekPackets' packets not yet read; under demuxMutex.
    std::deque<AVPacket*> peekedPackets;
};
