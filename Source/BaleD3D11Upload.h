#pragma once
#include "pch.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <vector>
#include "TexturePool.h"
#include "BaleFilmGrain.h"
#include "BaleMemoryLedger.h"
#include "DirectXInteropHelper.h"
#include "VideoFrameProcessor.h"

// Bale debug: wall time per upload stage on the producing thread, summed per 240-frame window.
struct BaleUploadTiming
{
    enum Stage { Gap, Map, Fill, Unmap, Gpu, Flush, Sample, Count };
    int64_t sum[Count]{};
    int64_t peak[Count]{};
    unsigned frames = 0;
    int64_t lastEnd = 0;

    static int64_t Now()
    {
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        return t.QuadPart;
    }

    static double Ms(int64_t ticks)
    {
        static const double perMs = []
        {
            LARGE_INTEGER f;
            QueryPerformanceFrequency(&f);
            return static_cast<double>(f.QuadPart) / 1000.0;
        }();
        return static_cast<double>(ticks) / perMs;
    }

    void Add(Stage stage, int64_t ticks)
    {
        sum[stage] += ticks;
        if (ticks > peak[stage]) peak[stage] = ticks;
    }

    // Called once per staged frame, after its sample. Logs average/max ms per stage.
    // path: 0 staged (fill = swscale into the staging texture, gpu = grain or copy submit). Decode-ahead
    // also uses Now/Ms for its own timing.
    void EndFrame(int path)
    {
        lastEnd = Now();
        if (++frames < 240) return;
        auto avg = [&](Stage stage) { return Ms(sum[stage]) / frames; };
        auto top = [&](Stage stage) { return Ms(peak[stage]); };
        av_log(nullptr, AV_LOG_INFO,
            "Bale D3D11 upload timing: frames=%u repack=%d avg/max ms gap=%.2f/%.1f map=%.2f/%.1f fill=%.2f/%.1f "
            "unmap=%.2f/%.1f gpu=%.2f/%.1f flush=%.2f/%.1f sample=%.2f/%.1f.\n",
            frames, path, avg(Gap), top(Gap), avg(Map), top(Map), avg(Fill), top(Fill),
            avg(Unmap), top(Unmap), avg(Gpu), top(Gpu), avg(Flush), top(Flush), avg(Sample), top(Sample));
        for (int i = 0; i < Count; i++) sum[i] = peak[i] = 0;
        frames = 0;
    }
};

// Bale: software AV1 output on the MSS device, in pooled NV12/P010 textures handed to MF.
// The CPU writes each converted frame into a STAGING ring texture, and a D3D11 copy or the D3D11
// grain pass moves it into a plain render-target texture (no D3D12).
// Decode/seek serialize SetOutput/Map/Create*Sample/Flush. Processed can arrive on any MF thread.
class BaleD3D11Upload : public std::enable_shared_from_this<BaleD3D11Upload>
{
public:
    // A mapped staging texture; Create*Sample unmaps it, so does the destructor.
    struct Mapping
    {
        winrt::com_ptr<ID3D11DeviceContext> context;
        winrt::com_ptr<ID3D11Texture2D> texture;
        D3D11_MAPPED_SUBRESOURCE mapped{};

        Mapping() = default;
        Mapping(const Mapping&) = delete;
        Mapping& operator=(const Mapping&) = delete;
        ~Mapping() { Unmap(); }

        void Unmap()
        {
            if (mapped.pData)
            {
                context->Unmap(texture.get(), 0);
                mapped.pData = nullptr;
            }
        }
    };

    BaleD3D11Upload(winrt::com_ptr<ID3D11Device> device, winrt::com_ptr<ID3D11DeviceContext> context)
        : device(device), context(context), texturePool(device, 0)
    {
    }

    ~BaleD3D11Upload()
    {
        Reset();
    }

    // Output size/format for the next sample; a change drops every texture (Reset).
    void SetOutput(UINT width, UINT height, DXGI_FORMAT format)
    {
        if (width != outputDesc.Width || height != outputDesc.Height || format != outputDesc.Format)
        {
            Reset();
            outputDesc = {};
            outputDesc.Width = width;
            outputDesc.Height = height;
            outputDesc.Format = format;
        }
    }

    // Staged: maps the next texture of a small STAGING ring of the SetOutput size for the CPU to fill.
    // WRITE (not DISCARD): Map waits if the GPU still reads that texture from three frames ago.
    HRESULT Map(UINT width, UINT height, DXGI_FORMAT format, Mapping& target)
    {
        SetOutput(width, height, format);
        return MapStaging(width, height, format, target);
    }

    // Staged, with a processing stage: the ring at the decoded size and the stage's input format, which
    // differ from the pooled output's (SetOutput: the stage's output size and format).
    HRESULT MapStaging(UINT width, UINT height, DXGI_FORMAT format, Mapping& target)
    {
        if (width != stagingWidth || height != stagingHeight || format != stagingFormat)
        {
            for (auto& texture : stagingTextures) texture = nullptr;
            stagingWidth = width;
            stagingHeight = height;
            stagingFormat = format;
        }
        auto& staging = stagingTextures[nextStaging];
        if (!staging)
        {
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = width;
            desc.Height = height;
            desc.MipLevels = 1;
            desc.ArraySize = 1;
            desc.Format = format;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_STAGING;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            auto hr = device->CreateTexture2D(&desc, nullptr, staging.put());
            if (FAILED(hr))
            {
                av_log(nullptr, AV_LOG_WARNING, "Bale D3D11 upload CreateTexture2D STAGING failed (hr=0x%08X).\n", static_cast<unsigned>(hr));
                return hr;
            }
            BaleMemTrackTexture(staging.get(), BaleMemCategory::Dav1dUpload);
        }
        nextStaging = (nextStaging + 1) % stagingTextures.size();
        target.context = context;
        target.texture = staging;
        auto mapStart = BaleUploadTiming::Now();
        auto hr = context->Map(staging.get(), 0, D3D11_MAP_WRITE, 0, &target.mapped);
        timing.Add(BaleUploadTiming::Map, BaleUploadTiming::Now() - mapStart);
        if (FAILED(hr)) av_log(nullptr, AV_LOG_WARNING, "Bale D3D11 upload Map failed (hr=0x%08X).\n", static_cast<unsigned>(hr));
        return hr;
    }

    // Staged: unmaps `source` and copies it, or applies GPU grain from it, into a pooled texture.
    // A grain failure throws (the stream fails): dav1d no longer applies grain itself.
    MediaStreamSample CreateStagedSample(Mapping& source, TimeSpan position, IDirect3DSurface* surface,
        BaleFilmGrain& grain, const BaleGrainParams* params)
    {
        auto unmapStart = BaleUploadTiming::Now();
        source.Unmap();
        timing.Add(BaleUploadTiming::Unmap, BaleUploadTiming::Now() - unmapStart);
        return Publish(position, surface, params ? "staged grain" : "staged CopyResource", 0u, [&](ID3D11Texture2D* texture)
            {
                if (params) ApplyGrain(grain, *params, source.texture.get(), texture);
                else context->CopyResource(texture, source.texture.get());
                return true;
            });
    }

    // Staged, with a processing stage: unmaps `source` (the decoded size, the stage's input format), moves
    // it into a shader-readable texture (with GPU grain when `params`, else a copy) and runs `processor`
    // into a pooled texture of the SetOutput size and format. The processor is initialized on this
    // uploader's device the first time. Any failure throws (the stream fails; never an unprocessed frame).
    MediaStreamSample CreateProcessedSample(Mapping& source, TimeSpan position, IDirect3DSurface* surface, BaleFilmGrain& grain,
        const BaleGrainParams* params, VideoFrameProcessor& processor, const VideoFrameColorInfo& color, UINT sourceWidth, UINT sourceHeight)
    {
        auto unmapStart = BaleUploadTiming::Now();
        source.Unmap();
        timing.Add(BaleUploadTiming::Unmap, BaleUploadTiming::Now() - unmapStart);
        return Publish(position, surface, "staged stage", processor.OutputBindFlags(), [&](ID3D11Texture2D* texture)
            {
                D3D11_TEXTURE2D_DESC sourceDesc{};
                source.texture->GetDesc(&sourceDesc);
                D3D11_TEXTURE2D_DESC landingDesc{};
                if (landing) landing->GetDesc(&landingDesc);
                if (!landing || landingDesc.Width != sourceDesc.Width || landingDesc.Height != sourceDesc.Height ||
                    landingDesc.Format != sourceDesc.Format)
                {
                    landing = nullptr;
                    D3D11_TEXTURE2D_DESC desc{};
                    desc.Width = sourceDesc.Width;
                    desc.Height = sourceDesc.Height;
                    desc.MipLevels = 1;
                    desc.ArraySize = 1;
                    desc.Format = sourceDesc.Format;
                    desc.SampleDesc.Count = 1;
                    desc.Usage = D3D11_USAGE_DEFAULT;
                    // The grain pass draws into it; the stage reads it.
                    desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
                    winrt::check_hresult(device->CreateTexture2D(&desc, nullptr, landing.put()));
                    BaleMemTrackTexture(landing.get(), BaleMemCategory::OtherTextures);
                }
                if (params) ApplyGrain(grain, *params, source.texture.get(), landing.get());
                else context->CopyResource(landing.get(), source.texture.get());
                if (!processorReady)
                {
                    winrt::check_hresult(processor.Initialize(device.get(), outputDesc.Width, outputDesc.Height, sourceWidth, sourceHeight));
                    processorReady = true;
                }
                winrt::check_hresult(processor.Process(context.get(), landing.get(), 0, texture, color));
                if (!stageOutputLogged)
                {
                    stageOutputLogged = true;
                    D3D11_TEXTURE2D_DESC outputTextureDesc{};
                    texture->GetDesc(&outputTextureDesc);
                    av_log(nullptr, AV_LOG_INFO, "Bale tonemap output format=%s binds=0x%X (software stage)\n",
                        outputTextureDesc.Format == DXGI_FORMAT_P010 ? "P010" : processor.DithersOutputFormat(DXGI_FORMAT_NV12) ? "NV12 dithered" : "NV12",
                        outputTextureDesc.BindFlags & ~bindFlags);
                }
                return true;
            });
    }

    // Staged: creates the grain handle now (its self-test included), so a failure shows before the
    // first frame. Throws on failure, recorded in `grain`.
    void PrepareGrain(BaleFilmGrain& grain)
    {
        EnsureGrain(grain);
    }

    void EndGrain() { DestroyGrain(); }

    // Producer-thread only (same serialization as the Create*Sample calls).
    BaleUploadTiming timing;

    // A seek: takes the textures back from every sample MF still has and keeps them for the frames after it,
    // as the hardware and GPU decoder providers do. MF never raises Processed for samples it dropped at a seek,
    // yet keeps them (and their textures) until the source closes: dropping our references instead left one
    // generation of textures per skip alive (+58 MiB per skip at 1080p NV12 on the console, until
    // CreateTexture2D failed with E_OUTOFMEMORY against the 3328 MiB app limit).
    // created= in its log line counts the textures made so far: flat over skips means nothing is lost.
    // The returned textures go back oldest first, so the pool (last in, first out) hands out the newest ones,
    // never shown, before the oldest, which may be the picture still on screen.
    void Flush()
    {
        // Serialized with frame production, not tied to the thread that created the handle.
        DestroyGrain();
        std::lock_guard lock(samplesMutex);
        std::vector<TrackedSample> returned;
        returned.reserve(trackedSamples.size());
        for (auto& entry : trackedSamples)
        {
            DetachProcessed(entry.first, entry.second.token);
            returned.push_back(std::move(entry.second));
        }
        trackedSamples.clear();
        std::stable_sort(returned.begin(), returned.end(),
            [](const TrackedSample& a, const TrackedSample& b) { return a.position < b.position; });
        for (auto& tracked : returned)
        {
            ReturnToPool(std::move(tracked.texture));
        }
        av_log(nullptr, AV_LOG_INFO, "Bale D3D11 upload flush: returned=%zu pooled=%zu created=%u.\n",
            returned.size(), texturePool.PooledTextureCount(), createdTextures);
    }

    // Teardown or a new output size/format: drops every reference; MF keeps what it still holds alive.
    void Reset()
    {
        DestroyGrain();
        std::lock_guard lock(samplesMutex);
        for (auto& entry : trackedSamples)
        {
            DetachProcessed(entry.first, entry.second.token);
        }
        trackedSamples.clear();
        texturePool.Clear();
        outputDesc = {};
    }

private:
    // Fills a pooled texture of the SetOutput size with `draw`, then flushes and wraps it in a
    // tracked MF sample. Any failure throws (the provider latches it and fails the stream). A draw that
    // returns false left the texture untouched: it goes back to the pool and the sample is null.
    // `position` is read only after `draw` succeeded. `optionalBindFlags` (a stage's VideoFrameProcessor::
    // OutputBindFlags) are added to the texture until one with them can't be created; then never again.
    template <typename Draw>
    MediaStreamSample Publish(const TimeSpan& position, IDirect3DSurface* surface, const char* drawOperation, UINT optionalBindFlags, Draw&& draw)
    {
        auto stageStart = BaleUploadTiming::Now();
        auto stage = [&](BaleUploadTiming::Stage done)
        {
            auto now = BaleUploadTiming::Now();
            timing.Add(done, now - stageStart);
            stageStart = now;
        };
        const char* operation = "GetUploadTexture";
        try
        {
            winrt::com_ptr<ID3D11Texture2D> texture;
            {
                std::lock_guard lock(samplesMutex);
                if (texturePool.PooledTextureCount() == 0) createdTextures++;
                HRESULT hr = E_FAIL;
                if (optionalBindFlags && !optionalBindsRefused)
                {
                    hr = texturePool.GetUploadTexture(outputDesc.Width, outputDesc.Height, outputDesc.Format, bindFlags | optionalBindFlags, miscFlags, texture);
                    if (FAILED(hr))
                    {
                        optionalBindsRefused = true;
                        av_log(nullptr, AV_LOG_WARNING, "Bale D3D11 upload: output with bind flags 0x%X refused (hr=0x%08X); without them\n",
                            optionalBindFlags, static_cast<unsigned>(hr));
                    }
                }
                if (FAILED(hr)) hr = texturePool.GetUploadTexture(outputDesc.Width, outputDesc.Height, outputDesc.Format, bindFlags, miscFlags, texture);
                winrt::check_hresult(hr);
            }
            BaleMemTrackTexture(texture.get(), BaleMemCategory::Dav1dUpload);
            operation = drawOperation;
            if (!draw(texture.get()))
            {
                std::lock_guard lock(samplesMutex);
                texturePool.ReturnUploadTexture(std::move(texture));
                return MediaStreamSample{ nullptr };
            }
            stage(BaleUploadTiming::Gpu);
            operation = "CopyResource/GetDeviceRemovedReason";
            // CopyResource and Flush return void; device removal is the available HRESULT check.
            context->Flush();
            winrt::check_hresult(device->GetDeviceRemovedReason());
            stage(BaleUploadTiming::Flush);

            operation = "GetSurface";
            auto dxgiSurface = texture.as<IDXGISurface>();
            auto directSurface = DirectXInteropHelper::GetSurface(dxgiSurface);
            operation = "CreateFromDirect3D11Surface";
            auto sample = MediaStreamSample::CreateFromDirect3D11Surface(directSurface, position);
            operation = "track Processed";
            {
                std::lock_guard lock(samplesMutex);
                auto native = sample.as<winrt::Windows::Foundation::IUnknown>();
                auto token = sample.Processed(weak_handler(this, &BaleD3D11Upload::OnProcessed));
                try
                {
                    // MF can close the sample's surface (and timestamp) before Processed fires.
                    trackedSamples.emplace(native, TrackedSample{ token, texture, position });
                }
                catch (...)
                {
                    DetachProcessed(native, token);
                    throw;
                }
                // Count texture samples issued by this uploader, including decoded lookahead.
                if (++issuedSamples == 240)
                {
                    av_log(nullptr, AV_LOG_INFO, "Bale D3D11 upload steady: issued=%u processed=%u pooled=%zu.\n",
                        issuedSamples, processedSamples, texturePool.PooledTextureCount());
                }
            }
            stage(BaleUploadTiming::Sample);
            *surface = directSurface;
            return sample;
        }
        catch (...)
        {
            av_log(nullptr, AV_LOG_WARNING, "Bale D3D11 upload %s failed (hr=0x%08X).\n", operation, static_cast<unsigned>(winrt::to_hresult()));
            throw;
        }
    }

    void* grainHandle = nullptr; // Only the serialized producer/teardown owner touches this.
    void DestroyGrain()
    {
        if (grainHandle)
        {
            BaleGrainExports::Get().gpuDestroy(grainHandle);
            grainHandle = nullptr;
        }
    }

    void EnsureGrain(BaleFilmGrain& grain)
    {
        if (grainHandle) return;
        auto hr = BaleGrainExports::Get().gpuCreate(device.get(), context.get(), &grainHandle);
        if (hr != S_OK || !grainHandle)
        {
            grain.GpuFailed(hr == S_OK ? E_UNEXPECTED : hr, true);
            DestroyGrain();
            winrt::throw_hresult(FAILED(hr) ? hr : E_FAIL);
        }
    }

    // Throws on failure after recording it in `grain` (the stream fails, no ungrained frame).
    void ApplyGrain(BaleFilmGrain& grain, const BaleGrainParams& params, ID3D11Texture2D* source, ID3D11Texture2D* target)
    {
        const auto& api = BaleGrainExports::Get();
        EnsureGrain(grain);
        auto hr = api.gpuApply(grainHandle, &params, source, target);
        if (hr == S_OK) return;
        grain.GpuFailed(hr, false);
        DestroyGrain();
        winrt::throw_hresult(FAILED(hr) ? hr : E_FAIL);
    }

    struct TrackedSample
    {
        winrt::event_token token;
        winrt::com_ptr<ID3D11Texture2D> texture;
        TimeSpan position;
    };

    void LogProcessedFailure() noexcept
    {
        // Benign event/cleanup problems must not poison subsequent D3D uploads.
        auto hr = winrt::to_hresult();
        if (!processedFailureLogged.exchange(true))
        {
            av_log(nullptr, AV_LOG_WARNING, "Bale D3D11 upload OnProcessed failed (hr=0x%08X).\n", static_cast<unsigned>(hr));
        }
    }

    void DetachProcessed(winrt::Windows::Foundation::IUnknown const& sample, winrt::event_token token) noexcept
    {
        try
        {
            sample.as<MediaStreamSample>().Processed(token);
        }
        catch (...)
        {
            LogProcessedFailure();
        }
    }

    void OnProcessed(MediaStreamSample const& sender, winrt::Windows::Foundation::IInspectable const&)
    {
        try
        {
            std::lock_guard lock(samplesMutex);
            auto native = sender.as<winrt::Windows::Foundation::IUnknown>();
            auto entry = trackedSamples.find(native);
            if (entry == trackedSamples.end()) return; // Already returned by Flush, or dropped by Reset.
            auto tracked = std::move(entry->second);
            trackedSamples.erase(entry); // Release tracking even if cleanup or pool allocation throws.
            DetachProcessed(native, tracked.token);
            ReturnToPool(std::move(tracked.texture));
            if (++processedSamples <= 3)
            {
                av_log(nullptr, AV_LOG_INFO, "Bale D3D11 upload Processed index=%u position_ms=%lld.\n",
                    processedSamples, static_cast<long long>(tracked.position.count() / 10000));
            }
        }
        catch (...)
        {
            // Drop this texture on a cleanup failure, but never throw out of an MF event handler.
            LogProcessedFailure();
        }
    }

    // Caller holds samplesMutex. No cap: a texture is only created when the pool is empty, so the pool never holds
    // more than were in flight at once. A cap below that (32 in bale.139) released textures MF still keeps, and
    // their replacements grew the memory again (1080p HEVC 4:2:2 HDR10 through the stage has 50 in flight).
    void ReturnToPool(winrt::com_ptr<ID3D11Texture2D> texture)
    {
        texturePool.ReturnUploadTexture(std::move(texture));
    }

    winrt::com_ptr<ID3D11Device> device;
    winrt::com_ptr<ID3D11DeviceContext> context;
    TexturePool texturePool;
    // The grain pass draws into the target (render target); MF reads it.
    UINT bindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    UINT miscFlags = 0;
    bool optionalBindsRefused = false; // a stage's optional output binds failed once (samplesMutex)
    bool stageOutputLogged = false;    // producer thread
    // Protected by samplesMutex; totals survive Flush, so each diagnostic is logged once per uploader.
    unsigned issuedSamples = 0;
    unsigned processedSamples = 0;
    unsigned createdTextures = 0; // pooled output textures created (an empty pool at a request), since construction
    D3D11_TEXTURE2D_DESC outputDesc{}; // Pooled output size/format; only Width/Height/Format are used.
    std::array<winrt::com_ptr<ID3D11Texture2D>, 3> stagingTextures; // Staged path; producer-only.
    UINT stagingWidth = 0;
    UINT stagingHeight = 0;
    DXGI_FORMAT stagingFormat = DXGI_FORMAT_UNKNOWN;
    winrt::com_ptr<ID3D11Texture2D> landing; // Staged with a stage: the stage's shader-readable input.
    bool processorReady = false;             // The stage was initialized on this device.
    size_t nextStaging = 0;
    std::map<winrt::Windows::Foundation::IUnknown, TrackedSample> trackedSamples;
    std::mutex samplesMutex;
    std::atomic<bool> processedFailureLogged{ false };
};
