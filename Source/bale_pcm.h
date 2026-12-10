#ifndef BALE_PCM_H
#define BALE_PCM_H

/* PCM / LPCM decode in Bale's bale_gpu.dll (bale_pcm_*), ABI 1: an alternative to FFmpeg's pcm_u8, pcm_s8,
   pcm_s16le/be, pcm_s24le/be, pcm_s32le/be, pcm_f32le/be, pcm_f64le/be, pcm_bluray and pcm_dvd decoders, used by
   this fork when MediaSourceConfig.FFmpegOptions has bale_pcm_decoder=1 and every export below resolves. Written
   from the format descriptions (no FFmpeg code); Linux A/B against FFmpeg: byte-identical output, the same frame
   count per packet and, for Blu-ray/DVD, the same rate and layout per packet, on 89 files (WAV, Matroska, MOV,
   MP4, M2TS, VOB/MPEG-PS; 1-8 channels; 32-192 kHz; 16/20/24-bit DVD).

   Output: always INTERLEAVED (as FFmpeg's PCM decoders), in exactly FFmpeg's sample format for the codec:
     U8:  pcm_u8 (as is), pcm_s8 (value + 128)
     S16: pcm_s16le/be; pcm_bluray and pcm_dvd at 16 bits
     S32: pcm_s32le/be (as is); pcm_s24le/be, pcm_bluray 24-bit and pcm_dvd 20/24-bit LEFT-JUSTIFIED (value shifted
          left by 32 - bits_per_raw_sample, e.g. << 8 for 24-bit, << 12 for 20-bit)
     FLT: pcm_f32le/be;  DBL: pcm_f64le/be (bit copies)
   Samples are in native byte order. Channel order: container PCM as coded (the container's order); Blu-ray
   reordered into ascending channel_mask bit order (FFmpeg's order, e.g. coded L R C Ls Rs LFE -> L R C LFE Ls Rs);
   DVD as coded, with FFmpeg's default layout for the channel count (3 ch = FL FR LFE).

   Packets: container PCM takes any number of whole sample frames; a trailing partial frame is dropped (no carry),
   a packet shorter than one frame is E_DATA. Blu-ray: a 4-byte header + big-endian samples (odd channel counts are
   coded with one empty channel, dropped). DVD: the 3-byte LPCM header (after the 3 bytes the MPEG-PS demuxer
   strips) + samples; 20/24-bit come in sample groups that may straddle packets, so up to one block of bytes is
   carried into the next packet (bale_pcm_reset drops it). One difference from FFmpeg: a DVD packet shorter than
   one block with nothing carried is kept for the next packet (FFmpeg drops those bytes); real packs never do this.

   Format changes (Blu-ray/DVD only, whose rate and layout come from each packet): bale_pcm_decode returns
   BALE_PCM_FORMAT_CHANGED with *block FILLED when the block's sample_rate, channels, channel_mask, format or
   bits_per_raw_sample differ from the previous block returned on this handle, and for its first block. Reconfigure
   from *block, then consume it like a BLOCK. bale_pcm_reset keeps the last format (no spurious change after a
   seek). Container PCM never returns it: rate and layout are the container's.

   Threading: a handle is used by one thread at a time (the caller serialises); different handles are independent.
   Memory: the DVD carry is fixed-size; the output buffer (64 KiB reserved at create) grows, never shrinks, only when
   a packet's output is larger than any before, so steady playback does not allocate. No call logs anything. A
   caught internal failure returns E_DATA (the handle is rebuilt as new, keeping the create arguments) or NULL from
   create. */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* bale_pcm_decode results. */
#define BALE_PCM_NO_OUTPUT 0      /* packet taken, no whole sample frame yet (DVD carry, or a Blu-ray packet with no
                                     whole frame); *block is not filled */
#define BALE_PCM_BLOCK 1          /* *block was filled */
#define BALE_PCM_FORMAT_CHANGED 2 /* *block was filled and its format differs from the previous block (see above) */
#define BALE_PCM_E_ARG (-1)       /* null handle/pointer or empty packet */
#define BALE_PCM_E_DATA (-2)      /* packet shorter than one sample frame or header, or an internal failure; drop it
                                     and continue, the handle stays usable */
#define BALE_PCM_E_FORMAT (-3)    /* Blu-ray/DVD header asks for something unsupported (Blu-ray 20-bit, reserved rate
                                     or channel assignment; DVD 28-bit), as FFmpeg refuses; *block not filled, the
                                     handle stays usable */

/* bale_pcm_create codec ids (Bale's own numbers, not FFmpeg's AVCodecID). */
#define BALE_PCM_CODEC_U8 1u
#define BALE_PCM_CODEC_S8 2u
#define BALE_PCM_CODEC_S16LE 3u
#define BALE_PCM_CODEC_S16BE 4u
#define BALE_PCM_CODEC_S24LE 5u
#define BALE_PCM_CODEC_S24BE 6u
#define BALE_PCM_CODEC_S32LE 7u
#define BALE_PCM_CODEC_S32BE 8u
#define BALE_PCM_CODEC_F32LE 9u
#define BALE_PCM_CODEC_F32BE 10u
#define BALE_PCM_CODEC_F64LE 11u
#define BALE_PCM_CODEC_F64BE 12u
#define BALE_PCM_CODEC_BLURAY 13u
#define BALE_PCM_CODEC_DVD 14u

/* BalePcmBlock.format (all interleaved; FFmpeg's AV_SAMPLE_FMT_U8/S16/S32/FLT/DBL). */
#define BALE_PCM_FORMAT_U8 1u
#define BALE_PCM_FORMAT_S16 2u
#define BALE_PCM_FORMAT_S32 3u
#define BALE_PCM_FORMAT_FLT 4u
#define BALE_PCM_FORMAT_DBL 5u

#define BALE_PCM_MAX_CHANNELS 32 /* container PCM */

typedef struct BalePcmBlock {
    /* `frames * channels` interleaved samples in `format`, `bytes` bytes. Owned by the handle; valid until the
       next decode, reset or destroy on it. */
    const void* data;
    uint64_t channel_mask;        /* WAVEFORMATEXTENSIBLE / AV_CH_* bits. Container PCM: the mask given to create
                                     (0 = unspecified). Blu-ray: from the header. DVD: FFmpeg's default for the count */
    uint32_t format;              /* BALE_PCM_FORMAT_* */
    uint32_t bits_per_raw_sample; /* significant bits: 8, 16, 20, 24 or 32 for integers (S32 holds them left-justified),
                                     32 or 64 for FLT/DBL */
    uint32_t channels;
    uint32_t frames;              /* samples per channel, > 0 */
    uint32_t sample_rate;         /* Blu-ray: 48000, 96000, 192000; DVD: 48000, 96000, 44100, 32000; container PCM: 0
                                     (the container's rate applies) */
    uint32_t bytes;               /* frames * channels * bytes per sample */
    uint32_t reserved[2];         /* zero */
} BalePcmBlock;

uint32_t bale_pcm_abi_version(void); /* returns 1 */

/* codec: BALE_PCM_CODEC_*. Container PCM (U8..F64BE): channels 1..BALE_PCM_MAX_CHANNELS from the container, and
   channel_mask 0 (unspecified) or a mask with exactly `channels` bits set; both only describe the output.
   BLURAY/DVD: channels and channel_mask must be 0 (each packet's header gives them). Returns NULL for anything else
   or on failure; the caller then keeps FFmpeg's decoder. */
void* bale_pcm_create(uint32_t codec, uint32_t channels, uint64_t channel_mask);

/* Decodes one demuxed packet. Returns NO_OUTPUT, BLOCK, FORMAT_CHANGED or a negative error. */
int32_t bale_pcm_decode(void* handle, const uint8_t* data, size_t size, BalePcmBlock* block);

/* Drops the bytes carried between packets (DVD); call it after a seek or flush. Null is a no-op. */
void bale_pcm_reset(void* handle);

void bale_pcm_destroy(void* handle);

#ifdef __cplusplus
}
#endif
#endif /* BALE_PCM_H */
