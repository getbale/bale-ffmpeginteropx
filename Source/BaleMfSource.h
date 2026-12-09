// Copyright 2019 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file (BSD-3-Clause; see NOTICE).
//
// Adapted for FFmpegInteropX from Chromium media/renderers/win/
// media_foundation_source_wrapper.* and media_foundation_stream_wrapper.*:
// no Chromium base/ dependencies, plain COM, one lock, work items on the
// Media Foundation multithreaded queue instead of a task runner.
//
// Experimental (Bale test branch test/custom-media-source): a custom
// IMFMediaSource that an IMFMediaEngine can play directly. It knows nothing of
// FFmpeg: samples and media types come from a SampleSource (below), a small
// interface with plain C types plus MF COM types, so it can later become a C ABI.
// Header-only because the project file is frozen; included from
// FFmpegMediaSource.cpp.

#pragma once
#include "pch.h"
#include <mferror.h>
#include <atomic>
#include <chrono>
#include <mutex>
#include <queue>
#include <vector>

#pragma comment(lib, "mfplat.lib")

#define BALE_MF_LOG(fmt, ...) av_log(nullptr, AV_LOG_INFO, "Bale MF source: " fmt "\n", __VA_ARGS__)

namespace BaleMf
{
    enum class StreamKind : int
    {
        Video = 0,
        Audio = 1,
    };

    // Where the samples come from. Times are 100 ns units on the presentation clock.
    // Calls may block (network reads); they are never made with a Source lock held, except
    // Seek and SwitchAudio, which MF expects to complete before the events they answer.
    class SampleSource
    {
    public:
        virtual ~SampleSource() = default;
        virtual int StreamCount() = 0;
        virtual StreamKind Kind(int stream) = 0;
        virtual HRESULT GetMediaType(int stream, IMFMediaType** type) = 0;
        // 0 = unknown.
        virtual int64_t Duration() = 0;
        // Positions every stream at or before position (a keyframe for video).
        virtual HRESULT Seek(int64_t position, int64_t* actual) = 0;
        // S_OK and a sample, S_FALSE at the end of the stream. feed: the audio feed serial the
        // sample came from (it grows with every SwitchAudio; 0 for video).
        virtual HRESULT NextSample(int stream, IMFSample** sample, uint64_t* feed) = 0;
        // Feed the audio stream from the audio track with this ordinal, continuing after the last
        // sample handed out. 0 = switched (newType set when the format differs, else null; feed =
        // the new feed serial), 1 = not possible, -1 = error.
        virtual int SwitchAudio(int ordinal, IMFMediaType** newType, uint64_t* feed) = 0;
        virtual void Close() = 0;
    };

    // Two Starts at the same position closer than this count as a repeat.
    constexpr auto RepeatWindow = std::chrono::milliseconds(2000);
    // Repeated Starts at the same position that still seek; later ones keep feeding (see Start).
    constexpr int MaxRepeatSeeks = 2;

    class Source;

    enum class State
    {
        Initialized,
        Started,
        Paused,
        Stopped,
        Shutdown,
    };

    class Stream final : public IMFMediaStream, public IMFAsyncCallback
    {
    public:
        Stream(Source* parent, std::recursive_mutex& lock, std::shared_ptr<SampleSource> samples, DWORD id, StreamKind kind)
            : m_parent(parent), m_lock(lock), m_samples(std::move(samples)), m_id(id), m_kind(kind)
        {
        }

        HRESULT Initialize(IMFMediaType* type)
        {
            HRESULT hr = MFCreateEventQueue(m_events.put());
            if (SUCCEEDED(hr)) hr = MFCreateStreamDescriptor(m_id, 1, &type, m_descriptor.put());
            winrt::com_ptr<IMFMediaTypeHandler> handler;
            if (SUCCEEDED(hr)) hr = m_descriptor->GetMediaTypeHandler(handler.put());
            if (SUCCEEDED(hr)) hr = handler->SetCurrentMediaType(type);
            return hr;
        }

        StreamKind Kind() const { return m_kind; }
        DWORD Id() const { return m_id; }

        // IUnknown
        STDMETHODIMP QueryInterface(REFIID riid, void** object) override
        {
            if (!object) return E_POINTER;
            if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFMediaEventGenerator) || riid == __uuidof(IMFMediaStream))
            {
                *object = static_cast<IMFMediaStream*>(this);
            }
            else if (riid == __uuidof(IMFAsyncCallback))
            {
                *object = static_cast<IMFAsyncCallback*>(this);
            }
            else
            {
                *object = nullptr;
                return E_NOINTERFACE;
            }
            AddRef();
            return S_OK;
        }
        STDMETHODIMP_(ULONG) AddRef() override { return ++m_refs; }
        STDMETHODIMP_(ULONG) Release() override
        {
            auto refs = --m_refs;
            if (refs == 0) delete this;
            return refs;
        }

        // IMFMediaEventGenerator. No lock: GetEvent may block.
        STDMETHODIMP GetEvent(DWORD flags, IMFMediaEvent** event) override { return m_events->GetEvent(flags, event); }
        STDMETHODIMP BeginGetEvent(IMFAsyncCallback* callback, IUnknown* state) override { return m_events->BeginGetEvent(callback, state); }
        STDMETHODIMP EndGetEvent(IMFAsyncResult* result, IMFMediaEvent** event) override { return m_events->EndGetEvent(result, event); }
        STDMETHODIMP QueueEvent(MediaEventType type, REFGUID extendedType, HRESULT status, const PROPVARIANT* value) override
        {
            return m_events->QueueEventParamVar(type, extendedType, status, value);
        }

        // IMFMediaStream
        STDMETHODIMP GetMediaSource(IMFMediaSource** source) override;
        STDMETHODIMP GetStreamDescriptor(IMFStreamDescriptor** descriptor) override
        {
            std::lock_guard lock(m_lock);
            if (m_state == State::Shutdown) return MF_E_SHUTDOWN;
            if (!descriptor) return E_POINTER;
            m_descriptor.copy_to(descriptor);
            return S_OK;
        }
        STDMETHODIMP RequestSample(IUnknown* token) override
        {
            std::lock_guard lock(m_lock);
            if (m_state == State::Shutdown) return MF_E_SHUTDOWN;
            if (m_state == State::Stopped || m_state == State::Initialized) return MF_E_MEDIA_SOURCE_WRONGSTATE;
            if (m_ended) return MF_E_END_OF_STREAM;
            // A null token still stands for one request.
            winrt::com_ptr<IUnknown> held;
            held.copy_from(token);
            m_tokens.push(std::move(held));
            SchedulePump();
            return S_OK;
        }

        // IMFAsyncCallback: the pump, one work item at a time per stream.
        STDMETHODIMP GetParameters(DWORD*, DWORD*) override { return E_NOTIMPL; }
        STDMETHODIMP Invoke(IMFAsyncResult*) override
        {
            Pump();
            return S_OK;
        }

        // Called by Source with the lock held.
        bool IsSelected() const { return m_selected; }
        void SetSelected(bool selected) { m_selected = selected; }
        bool HasEnded() const { return m_ended; }

        // Before a reader seek: a sample being fetched now is from the old position and is dropped.
        // Done before the seek, so a sample fetched after it is kept.
        void Invalidate() { ++m_generation; }

        HRESULT QueueStarted(const PROPVARIANT* position, bool seek)
        {
            // Chromium's fix: MF does not cancel an earlier pending seek. When requests are still
            // outstanding and nothing was delivered since the previous start, MEStreamTick at the
            // previous start tells downstream not to wait for data there.
            if (seek && !m_tokens.empty() && m_sentSinceStart == 0)
            {
                PROPVARIANT tick;
                PropVariantInit(&tick);
                tick.vt = VT_I8;
                tick.hVal.QuadPart = m_lastStart;
                HRESULT tickHr = m_events->QueueEventParamVar(MEStreamTick, GUID_NULL, S_OK, &tick);
                BALE_MF_LOG("stream %lu queued MEStreamTick position=%lld (hr=0x%08X)", m_id, static_cast<long long>(m_lastStart / 10000),
                    static_cast<unsigned>(tickHr));
            }
            m_lastStart = position->hVal.QuadPart;
            m_sentSinceStart = 0;
            m_ended = false;
            m_state = State::Started;
            m_startTime = std::chrono::steady_clock::now();
            m_logFirstSample = true;
            HRESULT hr = m_events->QueueEventParamVar(seek ? MEStreamSeeked : MEStreamStarted, GUID_NULL, S_OK, position);
            BALE_MF_LOG("stream %lu queued %s (hr=0x%08X)", m_id, seek ? "MEStreamSeeked" : "MEStreamStarted", static_cast<unsigned>(hr));
            SchedulePump();
            return hr;
        }

        // Start at the current position (no seek): keep the generation, the feed continues.
        HRESULT QueueResumed(const PROPVARIANT* position, bool seek)
        {
            m_state = State::Started;
            HRESULT hr = m_events->QueueEventParamVar(seek ? MEStreamSeeked : MEStreamStarted, GUID_NULL, S_OK, position);
            BALE_MF_LOG("stream %lu queued %s without a seek (hr=0x%08X)", m_id, seek ? "MEStreamSeeked" : "MEStreamStarted", static_cast<unsigned>(hr));
            SchedulePump();
            return hr;
        }

        HRESULT QueuePaused()
        {
            m_state = State::Paused;
            HRESULT hr = m_events->QueueEventParamVar(MEStreamPaused, GUID_NULL, S_OK, nullptr);
            BALE_MF_LOG("stream %lu queued MEStreamPaused (hr=0x%08X)", m_id, static_cast<unsigned>(hr));
            return hr;
        }

        HRESULT QueueStopped()
        {
            m_state = State::Stopped;
            ++m_generation;
            m_tokens = {};
            HRESULT hr = m_events->QueueEventParamVar(MEStreamStopped, GUID_NULL, S_OK, nullptr);
            BALE_MF_LOG("stream %lu queued MEStreamStopped (hr=0x%08X)", m_id, static_cast<unsigned>(hr));
            return hr;
        }

        // Samples from feed `feed` on carry a new format (an in-band audio track switch). Samples
        // of older feeds still being fetched are dropped: the decoder now expects the new format.
        void SetPendingFormat(IMFMediaType* type, uint64_t feed)
        {
            m_pendingFormat.copy_from(type);
            m_minFeed = feed;
            m_switchTime = std::chrono::steady_clock::now();
            m_logSwitch = true;
        }

        void MarkSwitched()
        {
            m_switchTime = std::chrono::steady_clock::now();
            m_logSwitch = true;
        }

        void Shutdown()
        {
            m_state = State::Shutdown;
            m_tokens = {};
            m_pendingFormat = nullptr;
            if (m_events) m_events->Shutdown();
            m_parent = nullptr;
        }

    private:
        ~Stream() = default;

        void SchedulePump()
        {
            if (m_pumpScheduled || m_state != State::Started || m_tokens.empty() || m_ended) return;
            m_pumpScheduled = true;
            AddRef(); // released at the end of Pump
            HRESULT hr = MFPutWorkItem2(MFASYNC_CALLBACK_QUEUE_MULTITHREADED, 0, this, nullptr);
            if (FAILED(hr))
            {
                m_pumpScheduled = false;
                Release();
                BALE_MF_LOG("stream %lu could not schedule a sample (hr=0x%08X)", m_id, static_cast<unsigned>(hr));
            }
        }

        void Pump();

        Source* m_parent;
        std::recursive_mutex& m_lock;
        std::shared_ptr<SampleSource> m_samples;
        std::atomic<ULONG> m_refs{ 1 };
        DWORD m_id;
        StreamKind m_kind;
        winrt::com_ptr<IMFMediaEventQueue> m_events;
        winrt::com_ptr<IMFStreamDescriptor> m_descriptor;
        // Bounded by MF: it keeps only a few requests outstanding per stream.
        std::queue<winrt::com_ptr<IUnknown>> m_tokens;
        winrt::com_ptr<IMFMediaType> m_pendingFormat;
        State m_state = State::Initialized;
        bool m_selected = false;
        bool m_ended = false;
        bool m_pumpScheduled = false;
        bool m_logFirstSample = false;
        bool m_logSwitch = false;
        uint64_t m_generation = 0;
        uint64_t m_minFeed = 0;
        int64_t m_lastStart = 0;
        uint64_t m_sentSinceStart = 0;
        std::chrono::steady_clock::time_point m_startTime{};
        std::chrono::steady_clock::time_point m_switchTime{};
    };

    class Source final : public IMFMediaSource
    {
    public:
        // 0 = created, else the failing HRESULT.
        static HRESULT Create(std::shared_ptr<SampleSource> samples, Source** result)
        {
            *result = nullptr;
            auto source = new (std::nothrow) Source(std::move(samples));
            if (!source) return E_OUTOFMEMORY;
            HRESULT hr = source->Initialize();
            if (FAILED(hr))
            {
                source->Shutdown();
                source->Release();
                return hr;
            }
            *result = source;
            return S_OK;
        }

        // IUnknown
        STDMETHODIMP QueryInterface(REFIID riid, void** object) override
        {
            if (!object) return E_POINTER;
            if (riid == __uuidof(IUnknown) || riid == __uuidof(IMFMediaEventGenerator) || riid == __uuidof(IMFMediaSource))
            {
                *object = static_cast<IMFMediaSource*>(this);
                AddRef();
                return S_OK;
            }
            *object = nullptr;
            return E_NOINTERFACE;
        }
        STDMETHODIMP_(ULONG) AddRef() override { return ++m_refs; }
        STDMETHODIMP_(ULONG) Release() override
        {
            auto refs = --m_refs;
            if (refs == 0) delete this;
            return refs;
        }

        // IMFMediaEventGenerator
        STDMETHODIMP GetEvent(DWORD flags, IMFMediaEvent** event) override { return m_events->GetEvent(flags, event); }
        STDMETHODIMP BeginGetEvent(IMFAsyncCallback* callback, IUnknown* state) override { return m_events->BeginGetEvent(callback, state); }
        STDMETHODIMP EndGetEvent(IMFAsyncResult* result, IMFMediaEvent** event) override { return m_events->EndGetEvent(result, event); }
        STDMETHODIMP QueueEvent(MediaEventType type, REFGUID extendedType, HRESULT status, const PROPVARIANT* value) override
        {
            return m_events->QueueEventParamVar(type, extendedType, status, value);
        }

        // IMFMediaSource
        STDMETHODIMP GetCharacteristics(DWORD* characteristics) override
        {
            std::lock_guard lock(m_lock);
            if (m_state == State::Shutdown) return MF_E_SHUTDOWN;
            if (!characteristics) return E_POINTER;
            *characteristics = MFMEDIASOURCE_CAN_SEEK | MFMEDIASOURCE_CAN_PAUSE;
            return S_OK;
        }

        STDMETHODIMP CreatePresentationDescriptor(IMFPresentationDescriptor** descriptor) override
        {
            std::lock_guard lock(m_lock);
            if (m_state == State::Shutdown) return MF_E_SHUTDOWN;
            if (!descriptor) return E_POINTER;
            return m_presentation->Clone(descriptor);
        }

        // https://learn.microsoft.com/windows/win32/api/mfidl/nf-mfidl-imfmediasource-start
        STDMETHODIMP Start(IMFPresentationDescriptor* descriptor, const GUID* timeFormat, const PROPVARIANT* startPosition) override
        {
            if (!descriptor || !startPosition) return E_INVALIDARG;
            if (timeFormat && *timeFormat != GUID_NULL) return MF_E_UNSUPPORTED_TIME_FORMAT;
            if (startPosition->vt != VT_EMPTY && startPosition->vt != VT_I8) return MF_E_UNSUPPORTED_TIME_FORMAT;

            std::lock_guard lock(m_lock);
            if (m_state == State::Shutdown) return MF_E_SHUTDOWN;

            bool hasPosition = startPosition->vt == VT_I8;
            int64_t requested = hasPosition ? startPosition->hVal.QuadPart : -1;
            // Chromium: from stopped (or new) it is a start; from started or paused, a new position
            // is a seek and VT_EMPTY continues where it is.
            bool wasRunning = m_state == State::Started || m_state == State::Paused;
            bool seekEvent = wasRunning && hasPosition;
            bool readerSeek = hasPosition || !wasRunning;
            int64_t position = hasPosition ? requested : (wasRunning ? m_lastPosition : 0);

            // Restart-loop guard. MF has been seen re-sending Start at the same position every
            // ~100 ms forever after a track switch. Each one would seek again and resend the same
            // first samples, which is what MF objected to. After MaxRepeatSeeks repeats inside
            // RepeatWindow, answer the Start without a reader seek: the feed continues forward.
            auto now = std::chrono::steady_clock::now();
            if (hasPosition && requested == m_lastRequested && now - m_lastRequestTime < RepeatWindow)
            {
                m_repeats++;
            }
            else
            {
                m_repeats = 0;
            }
            if (hasPosition)
            {
                m_lastRequested = requested;
                m_lastRequestTime = now;
            }
            bool suppressed = readerSeek && wasRunning && m_repeats > MaxRepeatSeeks;
            if (suppressed) readerSeek = false;

            BALE_MF_LOG("Start request position=%lld state=%d repeat=%d %s", static_cast<long long>(requested / 10000),
                static_cast<int>(m_state), m_repeats, suppressed ? "repeat suppressed, no seek" : (readerSeek ? "seek" : "continue"));

            HRESULT hr = S_OK;
            int64_t actual = position;
            if (readerSeek)
            {
                for (auto stream : m_streams) stream->Invalidate();
                auto seekStart = std::chrono::steady_clock::now();
                hr = m_samples->Seek(position, &actual);
                BALE_MF_LOG("seek position=%lld actual start=%lld ms=%.1f (hr=0x%08X)", static_cast<long long>(position / 10000),
                    static_cast<long long>(actual / 10000),
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - seekStart).count(), static_cast<unsigned>(hr));
                if (FAILED(hr))
                {
                    m_events->QueueEventParamVar(MEError, GUID_NULL, hr, nullptr);
                    return hr;
                }
            }
            m_lastPosition = position;

            // The event value is the requested position, as Chromium does: samples before it (from
            // the keyframe) are decoded and not shown. The keyframe time is only logged.
            PROPVARIANT value;
            PropVariantInit(&value);
            value.vt = VT_I8;
            value.hVal.QuadPart = position;

            DWORD count = 0;
            hr = descriptor->GetStreamDescriptorCount(&count);
            if (FAILED(hr)) return hr;
            std::vector<Stream*> started;
            for (DWORD i = 0; i < count; i++)
            {
                BOOL selected = FALSE;
                winrt::com_ptr<IMFStreamDescriptor> streamDescriptor;
                hr = descriptor->GetStreamDescriptorByIndex(i, &selected, streamDescriptor.put());
                if (FAILED(hr)) return hr;
                DWORD id = 0;
                hr = streamDescriptor->GetStreamIdentifier(&id);
                if (FAILED(hr)) return hr;
                if (id >= m_streams.size()) continue;
                auto stream = m_streams[id];
                if (selected)
                {
                    bool updated = stream->IsSelected();
                    hr = m_events->QueueEventParamUnk(updated ? MEUpdatedStream : MENewStream, GUID_NULL, S_OK, static_cast<IMFMediaStream*>(stream));
                    BALE_MF_LOG("queued %s for stream %lu (hr=0x%08X)", updated ? "MEUpdatedStream" : "MENewStream", id, static_cast<unsigned>(hr));
                    if (FAILED(hr)) return hr;
                    started.push_back(stream);
                }
                stream->SetSelected(selected != FALSE);
            }

            hr = m_events->QueueEventParamVar(seekEvent ? MESourceSeeked : MESourceStarted, GUID_NULL, S_OK, &value);
            BALE_MF_LOG("queued %s actual start=%lld (hr=0x%08X)", seekEvent ? "MESourceSeeked" : "MESourceStarted",
                static_cast<long long>(position / 10000), static_cast<unsigned>(hr));
            if (FAILED(hr)) return hr;

            for (auto stream : started)
            {
                hr = readerSeek ? stream->QueueStarted(&value, seekEvent) : stream->QueueResumed(&value, seekEvent);
                if (FAILED(hr)) return hr;
            }
            m_state = State::Started;
            m_presentationEnded = false;
            return S_OK;
        }

        STDMETHODIMP Stop() override
        {
            std::lock_guard lock(m_lock);
            if (m_state == State::Shutdown) return MF_E_SHUTDOWN;
            BALE_MF_LOG("Stop request state=%d", static_cast<int>(m_state));
            HRESULT hr = m_events->QueueEventParamVar(MESourceStopped, GUID_NULL, S_OK, nullptr);
            BALE_MF_LOG("queued MESourceStopped (hr=0x%08X)", static_cast<unsigned>(hr));
            for (auto stream : m_streams)
            {
                if (stream->IsSelected()) stream->QueueStopped();
            }
            m_state = State::Stopped;
            m_repeats = 0;
            return hr;
        }

        STDMETHODIMP Pause() override
        {
            std::lock_guard lock(m_lock);
            if (m_state == State::Shutdown) return MF_E_SHUTDOWN;
            BALE_MF_LOG("Pause request state=%d", static_cast<int>(m_state));
            if (m_state != State::Started) return MF_E_INVALID_STATE_TRANSITION;
            HRESULT hr = m_events->QueueEventParamVar(MESourcePaused, GUID_NULL, S_OK, nullptr);
            BALE_MF_LOG("queued MESourcePaused (hr=0x%08X)", static_cast<unsigned>(hr));
            for (auto stream : m_streams)
            {
                if (stream->IsSelected()) stream->QueuePaused();
            }
            m_state = State::Paused;
            return hr;
        }

        STDMETHODIMP Shutdown() override
        {
            std::shared_ptr<SampleSource> samples;
            {
                std::lock_guard lock(m_lock);
                if (m_state == State::Shutdown) return S_OK;
                BALE_MF_LOG("Shutdown request state=%d", static_cast<int>(m_state));
                m_state = State::Shutdown;
                for (auto stream : m_streams)
                {
                    stream->Shutdown();
                    stream->Release();
                }
                m_streams.clear();
                if (m_events) m_events->Shutdown();
                samples = std::move(m_samples);
            }
            if (samples) samples->Close();
            return S_OK;
        }

        // An audio track switch inside the source. 0 = switched, 1 = not possible, -1 = error.
        int SwitchAudio(int ordinal)
        {
            std::lock_guard lock(m_lock);
            if (m_state == State::Shutdown || !m_samples) return -1;
            Stream* audio = nullptr;
            for (auto stream : m_streams)
            {
                if (stream->Kind() == StreamKind::Audio) audio = stream;
            }
            if (!audio) return 1;
            auto start = std::chrono::steady_clock::now();
            winrt::com_ptr<IMFMediaType> newType;
            uint64_t feed = 0;
            int result = m_samples->SwitchAudio(ordinal, newType.put(), &feed);
            if (result == 0)
            {
                if (newType)
                {
                    audio->SetPendingFormat(newType.get(), feed);
                }
                else
                {
                    audio->MarkSwitched();
                }
            }
            BALE_MF_LOG("audio switch to ordinal %d: result=%d %s ms=%.1f", ordinal, result,
                result != 0 ? "unchanged" : (newType ? "format change in band" : "same format"),
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
            return result;
        }

        // A stream reached its end; with the lock held.
        void CheckEndOfPresentation()
        {
            if (m_presentationEnded) return;
            for (auto stream : m_streams)
            {
                if (stream->IsSelected() && !stream->HasEnded()) return;
            }
            m_presentationEnded = true;
            HRESULT hr = m_events->QueueEventParamVar(MEEndOfPresentation, GUID_NULL, S_OK, nullptr);
            BALE_MF_LOG("queued MEEndOfPresentation (hr=0x%08X)", static_cast<unsigned>(hr));
        }

    private:
        explicit Source(std::shared_ptr<SampleSource> samples) : m_samples(std::move(samples))
        {
        }

        ~Source()
        {
            for (auto stream : m_streams) stream->Release();
        }

        HRESULT Initialize()
        {
            HRESULT hr = MFCreateEventQueue(m_events.put());
            if (FAILED(hr)) return hr;
            int count = m_samples->StreamCount();
            std::vector<IMFStreamDescriptor*> descriptors;
            for (int i = 0; i < count; i++)
            {
                winrt::com_ptr<IMFMediaType> type;
                hr = m_samples->GetMediaType(i, type.put());
                if (FAILED(hr)) return hr;
                auto stream = new (std::nothrow) Stream(this, m_lock, m_samples, static_cast<DWORD>(i), m_samples->Kind(i));
                if (!stream) return E_OUTOFMEMORY;
                m_streams.push_back(stream);
                hr = stream->Initialize(type.get());
                if (FAILED(hr)) return hr;
                winrt::com_ptr<IMFStreamDescriptor> descriptor;
                stream->GetStreamDescriptor(descriptor.put());
                descriptors.push_back(descriptor.get());
            }
            hr = MFCreatePresentationDescriptor(static_cast<DWORD>(descriptors.size()), descriptors.data(), m_presentation.put());
            if (FAILED(hr)) return hr;
            // One video and one audio stream: select every stream.
            for (DWORD i = 0; i < descriptors.size(); i++)
            {
                m_presentation->SelectStream(i);
            }
            auto duration = m_samples->Duration();
            if (duration > 0) m_presentation->SetUINT64(MF_PD_DURATION, static_cast<UINT64>(duration));
            BALE_MF_LOG("created streams=%d duration=%lld", count, static_cast<long long>(duration / 10000));
            return S_OK;
        }

        std::atomic<ULONG> m_refs{ 1 };
        std::recursive_mutex m_lock;
        std::shared_ptr<SampleSource> m_samples;
        winrt::com_ptr<IMFMediaEventQueue> m_events;
        winrt::com_ptr<IMFPresentationDescriptor> m_presentation;
        std::vector<Stream*> m_streams;
        State m_state = State::Initialized;
        bool m_presentationEnded = false;
        int64_t m_lastPosition = 0;
        int64_t m_lastRequested = -1;
        std::chrono::steady_clock::time_point m_lastRequestTime{};
        int m_repeats = 0;
    };

    inline STDMETHODIMP Stream::GetMediaSource(IMFMediaSource** source)
    {
        std::lock_guard lock(m_lock);
        if (m_state == State::Shutdown || !m_parent) return MF_E_SHUTDOWN;
        if (!source) return E_POINTER;
        *source = m_parent;
        m_parent->AddRef();
        return S_OK;
    }

    inline void Stream::Pump()
    {
        for (;;)
        {
            uint64_t generation;
            {
                std::lock_guard lock(m_lock);
                if (m_state != State::Started || m_tokens.empty() || m_ended)
                {
                    m_pumpScheduled = false;
                    break;
                }
                generation = m_generation;
            }

            winrt::com_ptr<IMFSample> sample;
            uint64_t feed = 0;
            HRESULT hr = m_samples->NextSample(static_cast<int>(m_id), sample.put(), &feed);

            std::lock_guard lock(m_lock);
            if (m_state == State::Shutdown)
            {
                m_pumpScheduled = false;
                break;
            }
            if (generation != m_generation)
            {
                // Fetched across a seek or stop: drop it.
                continue;
            }
            if (sample && feed < m_minFeed)
            {
                // From the audio track before a format-changing switch: drop it.
                BALE_MF_LOG("stream %lu dropped a sample of the previous audio track", m_id);
                continue;
            }
            if (FAILED(hr))
            {
                m_events->QueueEventParamVar(MEError, GUID_NULL, hr, nullptr);
                BALE_MF_LOG("stream %lu sample failed, queued MEError (hr=0x%08X)", m_id, static_cast<unsigned>(hr));
                m_pumpScheduled = false;
                break;
            }
            if (hr == S_FALSE || !sample)
            {
                m_ended = true;
                hr = m_events->QueueEventParamVar(MEEndOfStream, GUID_NULL, S_OK, nullptr);
                BALE_MF_LOG("stream %lu queued MEEndOfStream (hr=0x%08X)", m_id, static_cast<unsigned>(hr));
                if (m_parent) m_parent->CheckEndOfPresentation();
                m_pumpScheduled = false;
                break;
            }

            LONGLONG time = 0;
            sample->GetSampleTime(&time);
            if (m_pendingFormat)
            {
                // MF's documented in-band change: update the stream's current type, then send
                // MEStreamFormatChanged with the new type before the first sample in it.
                winrt::com_ptr<IMFMediaTypeHandler> handler;
                HRESULT handlerHr = m_descriptor->GetMediaTypeHandler(handler.put());
                if (SUCCEEDED(handlerHr)) handlerHr = handler->SetCurrentMediaType(m_pendingFormat.get());
                HRESULT eventHr = m_events->QueueEventParamUnk(MEStreamFormatChanged, GUID_NULL, S_OK, m_pendingFormat.get());
                BALE_MF_LOG("stream %lu queued MEStreamFormatChanged before position=%lld (set type hr=0x%08X, hr=0x%08X)", m_id,
                    static_cast<long long>(time / 10000), static_cast<unsigned>(handlerHr), static_cast<unsigned>(eventHr));
                m_pendingFormat = nullptr;
            }

            auto token = std::move(m_tokens.front());
            m_tokens.pop();
            if (token) sample->SetUnknown(MFSampleExtension_Token, token.get());
            hr = m_events->QueueEventParamUnk(MEMediaSample, GUID_NULL, S_OK, sample.get());
            m_sentSinceStart++;
            if (m_logFirstSample || m_logSwitch)
            {
                auto since = m_logSwitch ? m_switchTime : m_startTime;
                BALE_MF_LOG("stream %lu first MEMediaSample after %s position=%lld ms=%.1f (hr=0x%08X)", m_id,
                    m_logSwitch ? "the audio switch" : "the start", static_cast<long long>(time / 10000),
                    std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - since).count(), static_cast<unsigned>(hr));
                m_logFirstSample = false;
                m_logSwitch = false;
            }
        }
        Release(); // the reference SchedulePump took
    }
}
