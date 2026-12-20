#pragma once
#include <cerrno>
#include <cstdint>

extern "C"
{
#include <libavformat/avformat.h>
}

// What FFmpegReader reads and seeks in place of libavformat, for a context that has no demuxer behind it.
// Read and Seek are called under FFmpegReader's demuxMutex.
class PacketReader
{
public:
    // Read's result when Interrupt ended it: no packet was taken, and nothing is wrong.
    static constexpr int Interrupted = AVERROR(EINTR);

    virtual ~PacketReader() = default;

    // av_read_frame for a blank packet: 0, or a negative AVERROR with the packet still blank.
    virtual int Read(AVFormatContext* context, AVPacket* packet) = 0;
    // avformat_seek_file: 0, or a negative AVERROR with the read position unchanged.
    virtual int Seek(AVFormatContext* context, int stream, int64_t min, int64_t ts, int64_t max, int flags) = 0;
    // Whether this Read error ends reading until a seek, as AVERROR_EOF always does. The others are retried,
    // counted against SkipErrors.
    virtual bool EndsReading(int error) const = 0;
    // Makes a running Read and the later ones return Interrupted, until it is taken off. From any thread, doesn't
    // block. Without an implementation, a running Read has to return by itself.
    virtual void Interrupt(bool) {}
};
