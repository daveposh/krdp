// SPDX-License-Identifier: LGPL-2.1-only OR LGPL-3.0-only OR LicenseRef-KDE-Accepted-LGPL

#include "AudioStream.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <vector>

#include <freerdp/codec/audio.h>
#include <freerdp/freerdp.h>
#include <freerdp/peer.h>
#include <freerdp/server/rdpsnd.h>

#include <pipewire/pipewire.h>
#include <spa/param/audio/format-utils.h>

#include "PeerContext_p.h"
#include "RdpConnection.h"
#include "krdp_logging.h"

namespace KRdp
{

namespace
{
std::once_flag s_pipewireInitFlag;

void ensurePipeWireInitialized()
{
    std::call_once(s_pipewireInitFlag, []() {
        pw_init(nullptr, nullptr);
    });
}
} // namespace

class KRDP_NO_EXPORT AudioStream::Private
{
public:
    using RdpsndContextPtr = std::unique_ptr<RdpsndServerContext, decltype(&rdpsnd_server_context_free)>;

    explicit Private(AudioStream *qq)
        : q(qq)
    {
    }

    AudioStream *q = nullptr;
    RdpConnection *session = nullptr;

    std::mutex rdpsndMutex;
    RdpsndContextPtr rdpsndContext{nullptr, rdpsnd_server_context_free};
    AUDIO_FORMAT srcFormat{};
    UINT16 selectedFormatIndex = 0;
    UINT16 selectedFormatTag = WAVE_FORMAT_PCM;
    bool initialized = false;
    bool initAttempted = false;
    std::atomic_bool formatSelected{false};

    // PipeWire capture state
    pw_thread_loop *pwLoop = nullptr;
    pw_context *pwContext = nullptr;
    pw_core *pwCore = nullptr;
    pw_stream *pwStream = nullptr;
    spa_hook streamListener{};
    uint32_t captureRate = 48000;
    uint16_t captureChannels = 2;
    uint32_t silentBlocks = 0;
    std::vector<int16_t> pcmChunkBuffer;
    std::chrono::steady_clock::time_point streamEpoch{};

    static void onRdpsndActivated(RdpsndServerContext *context)
    {
        auto *self = static_cast<AudioStream *>(context->data);
        if (!self) {
            return;
        }
        self->d->handleActivated(context);
    }

    void handleActivated(RdpsndServerContext *context)
    {
        int bestIndex = -1;
        int bestScore = -1;

        for (UINT16 i = 0; i < context->num_client_formats; ++i) {
            const AUDIO_FORMAT &fmt = context->client_formats[i];
            int score = -1;
            if (fmt.wFormatTag == WAVE_FORMAT_PCM && fmt.wBitsPerSample == 16 && (fmt.nChannels == 2 || fmt.nChannels == 1)) {
                score = 100;
                if (fmt.nChannels == 2) {
                    score += 50;
                }
                if (fmt.nSamplesPerSec == 48000) {
                    score += 40;
                } else if (fmt.nSamplesPerSec == 44100) {
                    score += 30;
                } else if (fmt.nSamplesPerSec >= 22050) {
                    score += 10;
                }
            } else if ((fmt.nChannels == 2 || fmt.nChannels == 1) && (fmt.nSamplesPerSec == 48000 || fmt.nSamplesPerSec == 44100)) {
                // Fallback for compressed formats supported by FreeRDP's DSP encoder
                score = (fmt.nSamplesPerSec == 48000 ? 20 : 15) + (fmt.nChannels == 2 ? 5 : 0);
            }

            if (score > bestScore) {
                bestScore = score;
                bestIndex = int(i);
            }
        }

        if (bestIndex < 0) {
            qCWarning(KRDP) << "RDPSND client offered no compatible audio formats (" << context->num_client_formats << "formats)";
            return;
        }

        const AUDIO_FORMAT &chosen = context->client_formats[bestIndex];
        const uint16_t channels = (chosen.nChannels == 1) ? 1 : 2;
        const uint32_t sampleRate = chosen.nSamplesPerSec > 0 ? chosen.nSamplesPerSec : 48000;

        {
            std::lock_guard lock(rdpsndMutex);
            srcFormat = {};
            srcFormat.wFormatTag = WAVE_FORMAT_PCM;
            srcFormat.nChannels = channels;
            srcFormat.nSamplesPerSec = sampleRate;
            srcFormat.wBitsPerSample = 16;
            srcFormat.nBlockAlign = channels * 2;
            srcFormat.nAvgBytesPerSec = sampleRate * srcFormat.nBlockAlign;
            srcFormat.cbSize = 0;
            srcFormat.data = nullptr;

            context->src_format = &srcFormat;
            context->latency = 20;

            const UINT rc = context->SelectFormat(context, static_cast<UINT16>(bestIndex));
            if (rc != CHANNEL_RC_OK) {
                qCWarning(KRDP) << "RDPSND SelectFormat failed with error" << rc;
                return;
            }
            selectedFormatIndex = static_cast<UINT16>(bestIndex);
            selectedFormatTag = chosen.wFormatTag;
            pcmChunkBuffer.clear();
            formatSelected.store(true, std::memory_order_release);
        }

        qCInfo(KRDP) << "RDPSND audio activated:" << audio_format_get_tag_string(chosen.wFormatTag) << sampleRate << "Hz" << channels << "ch";

        QMetaObject::invokeMethod(
            q,
            [q = this->q, sampleRate, channels]() {
                q->startCapture(sampleRate, channels);
            },
            Qt::QueuedConnection);
    }

    static void onPipeWireDestroy(void *userdata)
    {
        auto *d = static_cast<Private *>(userdata);
        d->pwStream = nullptr;
    }

    static void onPipeWireProcess(void *userdata)
    {
        auto *d = static_cast<Private *>(userdata);
        if (!d->pwStream) {
            return;
        }

        pw_buffer *buf = pw_stream_dequeue_buffer(d->pwStream);
        if (!buf) {
            return;
        }

        spa_buffer *spaBuf = buf->buffer;
        const spa_chunk *chunk = spaBuf->datas[0].chunk;
        if (spaBuf->datas[0].data && chunk && chunk->size > 0 && !(chunk->flags & SPA_CHUNK_FLAG_CORRUPTED)) {
            const uint32_t frameBytes = uint32_t(d->captureChannels) * sizeof(int16_t);
            const size_t nframes = chunk->size / frameBytes;
            const auto *samples = reinterpret_cast<const int16_t *>(static_cast<const uint8_t *>(spaBuf->datas[0].data) + chunk->offset);

            if (nframes > 0 && d->formatSelected.load(std::memory_order_acquire)) {
                bool isSilent = true;
                const size_t totalSamples = nframes * d->captureChannels;
                for (size_t i = 0; i < totalSamples; ++i) {
                    if (samples[i] != 0) {
                        isSilent = false;
                        break;
                    }
                }

                if (isSilent) {
                    ++d->silentBlocks;
                } else {
                    d->silentBlocks = 0;
                }

                // Keep sending ~300ms of trailing silence so decay tails finish cleanly,
                // then pause packets while completely silent.
                if (d->silentBlocks <= 30) {
                    const size_t targetFrames = std::max<size_t>(240, (d->captureRate * 20) / 1000); // 20 ms block (~960 frames @ 48 kHz)
                    const size_t targetSamples = targetFrames * d->captureChannels;

                    d->pcmChunkBuffer.insert(d->pcmChunkBuffer.end(), samples, samples + totalSamples);

                    while (d->pcmChunkBuffer.size() >= targetSamples) {
                        const auto now = std::chrono::steady_clock::now();
                        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(now - d->streamEpoch).count();
                        const UINT16 wTimestamp = static_cast<UINT16>(elapsedMs & 0xFFFF);
                        const UINT32 audioTimestamp = static_cast<UINT32>(elapsedMs);

                        {
                            std::lock_guard lock(d->rdpsndMutex);
                            if (d->rdpsndContext && d->formatSelected.load(std::memory_order_relaxed)) {
                                auto *ctx = d->rdpsndContext.get();
                                if (d->selectedFormatTag == WAVE_FORMAT_PCM && ctx->clientVersion >= 8 && ctx->SendSamples2) {
                                    // Bypass freerdp_dsp_encode(), which erroneously flips 0x8000 (treating 16-bit PCM as unsigned).
                                    ctx->SendSamples2(ctx,
                                                      d->selectedFormatIndex,
                                                      d->pcmChunkBuffer.data(),
                                                      targetSamples * sizeof(int16_t),
                                                      wTimestamp,
                                                      audioTimestamp);
                                } else if (d->selectedFormatTag == WAVE_FORMAT_PCM) {
                                    // Legacy RDPSND v7 fallback: pre-flip 0x8000 to cancel freerdp_dsp_encode's unsigned offset.
                                    std::vector<uint16_t> fixup(targetSamples);
                                    for (size_t i = 0; i < targetSamples; ++i) {
                                        fixup[i] = static_cast<uint16_t>(d->pcmChunkBuffer[i]) ^ 0x8000u;
                                    }
                                    ctx->SendSamples(ctx, fixup.data(), targetFrames, wTimestamp);
                                } else {
                                    ctx->SendSamples(ctx, d->pcmChunkBuffer.data(), targetFrames, wTimestamp);
                                }
                            }
                        }

                        d->pcmChunkBuffer.erase(d->pcmChunkBuffer.begin(), d->pcmChunkBuffer.begin() + static_cast<std::ptrdiff_t>(targetSamples));
                    }
                } else {
                    d->pcmChunkBuffer.clear();
                }
            }
        }

        pw_stream_queue_buffer(d->pwStream, buf);
    }
};

AudioStream::AudioStream(RdpConnection *session)
    : QObject(nullptr)
    , d(std::make_unique<Private>(this))
{
    d->session = session;
}

AudioStream::~AudioStream()
{
    close();
}

bool AudioStream::initialize(bool useStaticChannel)
{
    if (d->initialized || d->initAttempted) {
        return d->initialized;
    }
    d->initAttempted = true;

    auto *peerContext = reinterpret_cast<PeerContext *>(d->session->rdpPeerContext());
    if (!peerContext || !peerContext->virtualChannelManager) {
        return false;
    }

    std::lock_guard lock(d->rdpsndMutex);
    d->rdpsndContext.reset(rdpsnd_server_context_new(peerContext->virtualChannelManager));
    if (!d->rdpsndContext) {
        qCWarning(KRDP) << "Failed to allocate RDPSND server context";
        return false;
    }

    AUDIO_FORMAT *formats = audio_formats_new(2);
    if (!formats) {
        d->rdpsndContext.reset();
        return false;
    }

    // 48 kHz 16-bit stereo PCM (native PipeWire sample rate)
    formats[0].wFormatTag = WAVE_FORMAT_PCM;
    formats[0].nChannels = 2;
    formats[0].nSamplesPerSec = 48000;
    formats[0].wBitsPerSample = 16;
    formats[0].nBlockAlign = 4;
    formats[0].nAvgBytesPerSec = 48000 * 4;
    formats[0].cbSize = 0;
    formats[0].data = nullptr;

    // 44.1 kHz 16-bit stereo PCM fallback
    formats[1].wFormatTag = WAVE_FORMAT_PCM;
    formats[1].nChannels = 2;
    formats[1].nSamplesPerSec = 44100;
    formats[1].wBitsPerSample = 16;
    formats[1].nBlockAlign = 4;
    formats[1].nAvgBytesPerSec = 44100 * 4;
    formats[1].cbSize = 0;
    formats[1].data = nullptr;

    d->srcFormat = formats[0];

    d->rdpsndContext->server_formats = formats;
    d->rdpsndContext->num_server_formats = 2;
    d->rdpsndContext->src_format = &d->srcFormat;
    d->rdpsndContext->latency = 20;
    d->rdpsndContext->use_dynamic_virtual_channel = useStaticChannel ? FALSE : TRUE;
    d->rdpsndContext->rdpcontext = d->session->rdpPeerContext();
    d->rdpsndContext->data = this;
    d->rdpsndContext->Activated = &Private::onRdpsndActivated;

    const UINT rc = d->rdpsndContext->Initialize(d->rdpsndContext.get(), TRUE);
    if (rc != CHANNEL_RC_OK) {
        qCWarning(KRDP) << "Failed to initialize RDPSND server channel:" << rc;
        d->rdpsndContext.reset();
        return false;
    }

    d->initialized = true;
    qCInfo(KRDP) << "Initialized RDPSND audio server channel (" << (useStaticChannel ? "static" : "dynamic") << ")";
    return true;
}

void AudioStream::startCapture(uint32_t sampleRate, uint16_t channels)
{
    stopCapture();
    ensurePipeWireInitialized();

    d->captureRate = sampleRate;
    d->captureChannels = channels;
    d->silentBlocks = 0;
    d->streamEpoch = std::chrono::steady_clock::now();

    d->pwLoop = pw_thread_loop_new("krdp-audio", nullptr);
    if (!d->pwLoop) {
        qCWarning(KRDP) << "Failed to create PipeWire audio thread loop";
        return;
    }

    pw_thread_loop_lock(d->pwLoop);

    d->pwContext = pw_context_new(pw_thread_loop_get_loop(d->pwLoop), nullptr, 0);
    if (!d->pwContext) {
        pw_thread_loop_unlock(d->pwLoop);
        stopCapture();
        return;
    }

    if (pw_thread_loop_start(d->pwLoop) < 0) {
        pw_thread_loop_unlock(d->pwLoop);
        stopCapture();
        return;
    }

    d->pwCore = pw_context_connect(d->pwContext, nullptr, 0);
    if (!d->pwCore) {
        qCWarning(KRDP) << "Failed to connect to PipeWire daemon for audio capture";
        pw_thread_loop_unlock(d->pwLoop);
        stopCapture();
        return;
    }

    pw_properties *props = pw_properties_new(PW_KEY_MEDIA_TYPE,
                                             "Audio",
                                             PW_KEY_MEDIA_CATEGORY,
                                             "Capture",
                                             PW_KEY_MEDIA_ROLE,
                                             "Music",
                                             PW_KEY_APP_NAME,
                                             "KRDP Audio",
                                             PW_KEY_NODE_NAME,
                                             "krdp-audio-capture",
                                             PW_KEY_STREAM_CAPTURE_SINK,
                                             "true",
                                             PW_KEY_NODE_LATENCY,
                                             "480/48000",
                                             nullptr);

    d->pwStream = pw_stream_new(d->pwCore, "KRDP Audio Redirect", props);
    if (!d->pwStream) {
        pw_thread_loop_unlock(d->pwLoop);
        stopCapture();
        return;
    }

    static const pw_stream_events streamEvents = {
        .version = PW_VERSION_STREAM_EVENTS,
        .destroy = &Private::onPipeWireDestroy,
        .state_changed = nullptr,
        .control_info = nullptr,
        .io_changed = nullptr,
        .param_changed = nullptr,
        .add_buffer = nullptr,
        .remove_buffer = nullptr,
        .process = &Private::onPipeWireProcess,
        .drained = nullptr,
        .command = nullptr,
        .trigger_done = nullptr,
    };

    d->streamListener = {};
    pw_stream_add_listener(d->pwStream, &d->streamListener, &streamEvents, d.get());

    uint8_t podBuffer[1024];
    spa_pod_builder builder = SPA_POD_BUILDER_INIT(podBuffer, sizeof(podBuffer));
    spa_audio_info_raw audioInfo{};
    audioInfo.format = SPA_AUDIO_FORMAT_S16_LE;
    audioInfo.rate = sampleRate;
    audioInfo.channels = channels;
    audioInfo.position[0] = channels == 1 ? SPA_AUDIO_CHANNEL_MONO : SPA_AUDIO_CHANNEL_FL;
    if (channels > 1) {
        audioInfo.position[1] = SPA_AUDIO_CHANNEL_FR;
    }

    const spa_pod *param = spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &audioInfo);
    const auto flags = static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS | PW_STREAM_FLAG_RT_PROCESS);

    if (pw_stream_connect(d->pwStream, PW_DIRECTION_INPUT, PW_ID_ANY, flags, &param, 1) < 0) {
        qCWarning(KRDP) << "Failed to connect PipeWire audio capture stream";
        pw_thread_loop_unlock(d->pwLoop);
        stopCapture();
        return;
    }

    pw_thread_loop_unlock(d->pwLoop);
    qCInfo(KRDP) << "PipeWire audio capture started (" << sampleRate << "Hz," << channels << "ch)";
}

void AudioStream::stopCapture()
{
    if (d->pwLoop) {
        pw_thread_loop_stop(d->pwLoop);
    }
    if (d->pwStream) {
        spa_hook_remove(&d->streamListener);
        pw_stream_destroy(d->pwStream);
        d->pwStream = nullptr;
    }
    if (d->pwCore) {
        pw_core_disconnect(d->pwCore);
        d->pwCore = nullptr;
    }
    if (d->pwContext) {
        pw_context_destroy(d->pwContext);
        d->pwContext = nullptr;
    }
    if (d->pwLoop) {
        pw_thread_loop_destroy(d->pwLoop);
        d->pwLoop = nullptr;
    }
}

void AudioStream::close()
{
    d->formatSelected.store(false, std::memory_order_release);
    stopCapture();

    std::lock_guard lock(d->rdpsndMutex);
    if (d->rdpsndContext) {
        if (d->rdpsndContext->Stop) {
            d->rdpsndContext->Stop(d->rdpsndContext.get());
        }
        d->rdpsndContext.reset();
    }
    d->initialized = false;
    d->initAttempted = false;
}

} // namespace KRdp

#include "moc_AudioStream.cpp"
