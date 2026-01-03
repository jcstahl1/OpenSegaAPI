/*
* This file is part of the OpenParrot project - https://teknoparrot.com / https://github.com/teknogods
*
* See LICENSE and MENTIONS in the root of the source tree for information
* regarding licensing.
*/
extern "C" {
#include "opensegaapi.h"
}

#include <vector>
#define XAUDIO2_HELPER_FUNCTIONS
#include <xaudio2.h>
#include <wrl.h>
#define TSF_IMPLEMENTATION
#include "tsf.h"
#define CHECK_HR(exp) { HRESULT hr = exp; if (FAILED(hr)) { printf("failed %s: %08x\n", #exp, hr); abort(); } }
#pragma comment(lib, "xaudio2.lib")

namespace WRL = Microsoft::WRL;

const GUID OPEN_EAX_NULL_GUID;
const GUID OPEN_EAX_FREQUENCYSHIFTER_EFFECT;
const GUID OPEN_EAX_ECHO_EFFECT;
const GUID OPEN_EAX_REVERB_EFFECT;
const GUID OPEN_EAX_EQUALIZER_EFFECT;
const GUID OPEN_EAX_DISTORTION_EFFECT;
const GUID OPEN_EAX_AGCCOMPRESSOR_EFFECT;
const GUID OPEN_EAX_PITCHSHIFTER_EFFECT;
const GUID OPEN_EAX_FLANGER_EFFECT;
const GUID OPEN_EAX_VOCALMORPHER_EFFECT;
const GUID OPEN_EAX_AUTOWAH_EFFECT;
const GUID OPEN_EAX_RINGMODULATOR_EFFECT;
const GUID OPEN_EAX_CHORUS_EFFECT;

const GUID OPEN_EAXPROPERTYID_EAX40_FXSlot0;
const GUID OPEN_EAXPROPERTYID_EAX40_FXSlot1;
const GUID OPEN_EAXPROPERTYID_EAX40_FXSlot2;
const GUID OPEN_EAXPROPERTYID_EAX40_FXSlot3;

#include <concurrent_queue.h>
#include <functional>
#include <cstdint>
#include <cstring>

struct OPEN_segaapiBuffer_t;

#ifdef _DEBUG
void info(const char* format, ...)
{
	va_list args;
	char buffer[1024];

	va_start(args, format);
	int len = _vsnprintf_s(buffer, sizeof(buffer), format, args);
	va_end(args);

	buffer[len] = '\n';
	buffer[len + 1] = '\0';

	OutputDebugStringA(buffer);
}
#else
#define info(x) {}
#endif

class XA2Callback : public IXAudio2VoiceCallback
{
public:
	void __stdcall OnVoiceProcessingPassStart(UINT32 BytesRequired) override {}
	void __stdcall OnVoiceProcessingPassEnd() override {}
	void __stdcall OnStreamEnd() override {}
	void __stdcall OnBufferStart(void*) override {}
	void __stdcall OnLoopEnd(void*) override {}
	void __stdcall OnVoiceError(void*, HRESULT) override {}
	void __stdcall OnBufferEnd(void* cxt) override;

public:
	OPEN_segaapiBuffer_t* buffer;
};

// Per-submit context. For non-loop submissions, allocated on heap and freed in OnBufferEnd.
// For loop submissions, we keep one persistent instance in the buffer to avoid leaks.
struct SubmittedCtx
{
	XAUDIO2_BUFFER buf{};
	uint8_t* ownedAudio = nullptr;    // optional snapshot buffer
	unsigned int ownedBytes = 0;
	bool persistent = false;          // true for the loop ctx stored in OPEN_segaapiBuffer_t
};

struct OPEN_segaapiBuffer_t
{
	void* userData;
	OPEN_HAWOSEGABUFFERCALLBACK callback;
	bool synthesizer;
	bool loop;
	unsigned int channels;
	unsigned int startLoop;
	unsigned int endLoop;
	unsigned int endOffset;
	unsigned int sampleRate;
	unsigned int sampleFormat;
	uint8_t* data;
	size_t size;
	bool playing;
	bool paused;
	bool playWithSetup;
	bool ownsData;

	WAVEFORMATEX xaFormat;

	XAUDIO2_BUFFER xaBuffer; // legacy (no longer used for SubmitSourceBuffer; kept to minimize restructuring)
	IXAudio2SourceVoice* xaVoice;

	float sendVolumes[7];
	int sendChannels[7];
	OPEN_HAROUTING sendRoutes[7];
	float channelVolumes[6];

	tsf* synth;
	tsf_region* region;

	XA2Callback xaCallback;

	concurrency::concurrent_queue<std::function<void()>> defers;

	struct PendingBuffer { // Pending buffer queue for when XAudio2 queue is full
		unsigned int startOffset;
		unsigned int endOffset;
		bool isLoop;
		unsigned int loopStart;
		unsigned int loopEnd;
	};
	concurrency::concurrent_queue<PendingBuffer> pendingBuffers;

	// Persistent context for infinite-loop submissions (prevents heap leaks because OnBufferEnd won't fire).
	SubmittedCtx loopCtx;
	bool loopCtxActive = false;
};

static unsigned int bufferSampleSize(OPEN_segaapiBuffer_t* buffer)
{
	return buffer->channels * ((buffer->sampleFormat == OPEN_HASF_SIGNED_16PCM) ? 2 : 1);
}

static void freeOwnedAudio(SubmittedCtx& ctx)
{
	if (ctx.ownedAudio)
	{
		delete[] ctx.ownedAudio;
		ctx.ownedAudio = nullptr;
		ctx.ownedBytes = 0;
	}
}

// Submits a segment either by referencing the original buffer or by snapshot-copying the segment.
// Snapshot-copying is recommended for mapped/user memory to prevent tearing when the game rewrites the buffer.
static void submitSegment(
	OPEN_segaapiBuffer_t* buffer,
	unsigned int startOffsetBytes,
	unsigned int endOffsetBytes,
	bool doLoop,
	unsigned int loopStartBytes,
	unsigned int loopEndBytes
)
{
	if (!buffer || !buffer->xaVoice || !buffer->data || buffer->size == 0)
		return;

	const unsigned int sampleSize = bufferSampleSize(buffer);
	if (sampleSize == 0)
		return;

	// Align to frame boundaries to avoid truncation artifacts
	startOffsetBytes -= (startOffsetBytes % sampleSize);
	endOffsetBytes   -= (endOffsetBytes % sampleSize);

	if (endOffsetBytes <= startOffsetBytes)
	{
		startOffsetBytes = 0;
		endOffsetBytes = (unsigned int)buffer->size;
		endOffsetBytes -= (endOffsetBytes % sampleSize);
		if (endOffsetBytes <= startOffsetBytes)
			return;
	}

	// Copy-on-submit if caller supplies/mapped memory (highest risk of being rewritten while playing)
	const bool shouldSnapshot =
		(!buffer->ownsData); // user/mapped memory (or reused) -> snapshot to stabilize

	const unsigned int regionBytes = endOffsetBytes - startOffsetBytes;

	SubmittedCtx* ctx = nullptr;

	if (doLoop)
	{
		// Use persistent loop context to avoid heap leaks (OnBufferEnd may never fire for infinite loop).
		ctx = &buffer->loopCtx;
		ctx->persistent = true;

		// If we are replacing an existing loop, stop/flush first to ensure XAudio2 is no longer using old pointers.
		// This avoids dangling pointer use when swapping loop audio.
		if (buffer->loopCtxActive)
		{
			buffer->xaVoice->Stop();
			buffer->xaVoice->FlushSourceBuffers();
			buffer->loopCtxActive = false;
		}

		freeOwnedAudio(*ctx);
		std::memset(&ctx->buf, 0, sizeof(ctx->buf));
	}
	else
	{
		// One-shot submission: heap allocate and free in OnBufferEnd
		ctx = new SubmittedCtx{};
		ctx->persistent = false;
	}

	ctx->buf.Flags = 0;
	ctx->buf.pContext = ctx;

	if (shouldSnapshot)
	{
		ctx->ownedAudio = new uint8_t[regionBytes];
		ctx->ownedBytes = regionBytes;
		std::memcpy(ctx->ownedAudio, buffer->data + startOffsetBytes, regionBytes);

		ctx->buf.pAudioData = ctx->ownedAudio;
		ctx->buf.AudioBytes = regionBytes;

		// With snapshots, play starts at 0
		ctx->buf.PlayBegin = 0;
		ctx->buf.PlayLength = regionBytes / sampleSize;

		if (doLoop)
		{
			// Make loop points relative to snapshot start
			unsigned int relLoopStart = 0;
			unsigned int relLoopEnd = 0;

			if (loopStartBytes >= startOffsetBytes && loopEndBytes <= endOffsetBytes && loopEndBytes > loopStartBytes)
			{
				relLoopStart = (loopStartBytes - startOffsetBytes) / sampleSize;
				relLoopEnd = (loopEndBytes - startOffsetBytes) / sampleSize;

				if (relLoopEnd <= ctx->buf.PlayLength && relLoopEnd > relLoopStart)
				{
					ctx->buf.LoopBegin = relLoopStart;
					ctx->buf.LoopLength = relLoopEnd - relLoopStart;
					ctx->buf.LoopCount = XAUDIO2_LOOP_INFINITE;
				}
			}
		}
	}
	else
	{
		// Reference original stable memory (allocated by us)
		ctx->buf.pAudioData = buffer->data;
		ctx->buf.AudioBytes = (unsigned int)buffer->size;

		unsigned int playBegin = startOffsetBytes / sampleSize;
		unsigned int playLength = regionBytes / sampleSize;

		ctx->buf.PlayBegin = playBegin;
		ctx->buf.PlayLength = playLength;

		if (doLoop)
		{
			unsigned int loopBegin = loopStartBytes / sampleSize;
			unsigned int loopEnd = loopEndBytes / sampleSize;
			unsigned int playEnd = playBegin + playLength;

			if (loopBegin >= playBegin && loopEnd <= playEnd && loopEnd > loopBegin)
			{
				ctx->buf.LoopBegin = loopBegin;
				ctx->buf.LoopLength = loopEnd - loopBegin;
				ctx->buf.LoopCount = XAUDIO2_LOOP_INFINITE;
			}
		}
	}

	HRESULT hr = buffer->xaVoice->SubmitSourceBuffer(&ctx->buf);
	if (FAILED(hr))
	{
		info("submitSegment: SubmitSourceBuffer failed: 0x%08x", hr);

		// Cleanup on failure
		freeOwnedAudio(*ctx);
		if (!ctx->persistent)
			delete ctx;
		return;
	}

	if (doLoop)
		buffer->loopCtxActive = true;
}

void XA2Callback::OnBufferEnd(void* cxt)
{
	info("XA2Callback::OnBufferEnd - Buffer finished playing");

	// Free per-submit heap contexts (one-shot). Persistent loop ctx is not freed here.
	if (cxt)
	{
		auto* ctx = static_cast<SubmittedCtx*>(cxt);
		if (!ctx->persistent)
		{
			freeOwnedAudio(*ctx);
			delete ctx;
		}
	}

	// Execute deferred operations when the queue drains (do NOT flush here).
	std::function<void()> entry;
	for (;;)
	{
		XAUDIO2_VOICE_STATE vs{};
		if (buffer->xaVoice)
			buffer->xaVoice->GetState(&vs);

		if (vs.BuffersQueued > 0)
			break;

		if (!buffer->defers.try_pop(entry))
			break;

		entry();
	}

	// Submit pending buffer from overflow queue (if any)
	OPEN_segaapiBuffer_t::PendingBuffer pending{};
	XAUDIO2_VOICE_STATE vs{};
	if (buffer->xaVoice)
		buffer->xaVoice->GetState(&vs);

	// Only submit when we are below a safe queue size
	const int MAX_XAUDIO_BUFFERS = 60;
	if (vs.BuffersQueued < MAX_XAUDIO_BUFFERS && buffer->pendingBuffers.try_pop(pending))
	{
		info("XA2Callback::OnBufferEnd - Submitting pending buffer from queue");
		submitSegment(
			buffer,
			pending.startOffset,
			pending.endOffset,
			pending.isLoop,
			pending.loopStart,
			pending.loopEnd
		);
	}
}

template <typename TFn>
void defer_buffer_call(OPEN_segaapiBuffer_t* buffer, const TFn& fn)
{
	// Do not flush here (flushing causes audible discontinuities).
	// Instead, queue the op to run when the buffer queue drains in OnBufferEnd.
	if (buffer && buffer->xaVoice)
	{
		XAUDIO2_VOICE_STATE vs{};
		buffer->xaVoice->GetState(&vs);
		if (vs.BuffersQueued > 0)
		{
			buffer->defers.push(fn);
			return;
		}
	}
	fn();
}

static void dumpWaveBuffer(const char* path, unsigned int channels, unsigned int sampleRate, unsigned int sampleBits, void* data, size_t size)
{
	info("dumpWaveBuffer path %s channels %d sampleRate %d sampleBits %d size %d", path, channels, sampleRate, sampleBits, size);

	struct RIFF_Header
	{
		char chunkID[4];
		long chunkSize;
		char format[4];
	};

	struct WAVE_Format
	{
		char subChunkID[4];
		long subChunkSize;
		short audioFormat;
		short numChannels;
		long sampleRate;
		long byteRate;
		short blockAlign;
		short bitsPerSample;
	};

	struct WAVE_Data
	{
		char subChunkID[4];
		long subChunk2Size;
	};

	FILE* soundFile = NULL;
	struct WAVE_Format wave_format;
	struct RIFF_Header riff_header;
	struct WAVE_Data wave_data;

	soundFile = fopen(path, "wb");
	if (soundFile == NULL)
	{
		info("dumpWaveBuffer: Failed to open file %s", path);
		return;
	}

	riff_header.chunkID[0] = 'R';
	riff_header.chunkID[1] = 'I';
	riff_header.chunkID[2] = 'F';
	riff_header.chunkID[3] = 'F';
	riff_header.format[0] = 'W';
	riff_header.format[1] = 'A';
	riff_header.format[2] = 'V';
	riff_header.format[3] = 'E';

	fwrite(&riff_header, sizeof(struct RIFF_Header), 1, soundFile);

	wave_format.subChunkID[0] = 'f';
	wave_format.subChunkID[1] = 'm';
	wave_format.subChunkID[2] = 't';
	wave_format.subChunkID[3] = ' ';

	wave_format.audioFormat = 1;
	wave_format.sampleRate = sampleRate;
	wave_format.numChannels = channels;
	wave_format.bitsPerSample = sampleBits;
	wave_format.byteRate = (sampleRate * sampleBits * channels) / 8;
	wave_format.blockAlign = (sampleBits * channels) / 8;
	wave_format.subChunkSize = 16;

	fwrite(&wave_format, sizeof(struct WAVE_Format), 1, soundFile);

	wave_data.subChunkID[0] = 'd';
	wave_data.subChunkID[1] = 'a';
	wave_data.subChunkID[2] = 't';
	wave_data.subChunkID[3] = 'a';

	wave_data.subChunk2Size = (long)size;

	fwrite(&wave_data, sizeof(struct WAVE_Data), 1, soundFile);
	fwrite(data, wave_data.subChunk2Size, 1, soundFile);

	fclose(soundFile);
}

static void updateSynthOnPlay(OPEN_segaapiBuffer_t* buffer, unsigned int offset, size_t length)
{
	// TODO (unchanged)
}

static void resetBuffer(OPEN_segaapiBuffer_t* buffer)
{
	buffer->startLoop = 0;
	buffer->endOffset = (unsigned int)buffer->size;
	buffer->endLoop = (unsigned int)buffer->size;
	buffer->loop = false;
	buffer->paused = false;
	buffer->playWithSetup = false;
	buffer->sendRoutes[0] = OPEN_HA_FRONT_LEFT_PORT;
	buffer->sendRoutes[1] = OPEN_HA_FRONT_RIGHT_PORT;
	buffer->sendRoutes[2] = OPEN_HA_UNUSED_PORT;
	buffer->sendRoutes[3] = OPEN_HA_UNUSED_PORT;
	buffer->sendRoutes[4] = OPEN_HA_UNUSED_PORT;
	buffer->sendRoutes[5] = OPEN_HA_UNUSED_PORT;
	buffer->sendRoutes[6] = OPEN_HA_UNUSED_PORT;
	buffer->sendVolumes[0] = 0.0f;
	buffer->sendVolumes[1] = 0.0f;
	buffer->sendVolumes[2] = 0.0f;
	buffer->sendVolumes[3] = 0.0f;
	buffer->sendVolumes[4] = 0.0f;
	buffer->sendVolumes[5] = 0.0f;
	buffer->sendVolumes[6] = 0.0f;
	buffer->channelVolumes[0] = 1.0f;
	buffer->channelVolumes[1] = 1.0f;
	buffer->channelVolumes[2] = 1.0f;
	buffer->channelVolumes[3] = 1.0f;
	buffer->channelVolumes[4] = 1.0f;
	buffer->channelVolumes[5] = 1.0f;
	buffer->sendChannels[0] = 0;
	buffer->sendChannels[1] = 1;
	buffer->sendChannels[2] = 0;
	buffer->sendChannels[3] = 0;
	buffer->sendChannels[4] = 0;
	buffer->sendChannels[5] = 0;
	buffer->sendChannels[6] = 0;

	// Free old resources if they exist
	if (buffer->synth)
	{
		TSF_FREE(buffer->synth);
	}
	if (buffer->region)
	{
		delete buffer->region;
	}

	auto res = (tsf*)TSF_MALLOC(sizeof(tsf));
	TSF_MEMSET(res, 0, sizeof(tsf));
	res->presetNum = 0;
	res->outSampleRate = buffer->sampleRate;

	buffer->synth = res;

	tsf_region* region = new tsf_region;
	memset(region, 0, sizeof(tsf_region));

	tsf_region_clear(region, 0);

	region->ampenv.delay = 0;
	region->ampenv.hold = 300.0f;
	region->ampenv.attack = 0;
	region->ampenv.decay = 0;
	region->ampenv.release = 0;
	region->ampenv.sustain = 0;

	buffer->region = region;
}

static WRL::ComPtr<IXAudio2> g_xa2;
static IXAudio2MasteringVoice* g_masteringVoice;
static IXAudio2SubmixVoice* g_submixVoices[6];

static void updateBufferNew(OPEN_segaapiBuffer_t* buffer, unsigned int offset, size_t length)
{
	info("updateBufferNew offset=%08X length=%08X", offset, length);

	if (buffer->xaVoice == NULL)
	{
		info("updateBufferNew: xaVoice is NULL!");
		return;
	}

	unsigned int sampleSize = bufferSampleSize(buffer);
	if (sampleSize == 0)
	{
		info("updateBufferNew: Invalid buffer sample size (0)!");
		return;
	}

	XAUDIO2_VOICE_STATE vs{};
	buffer->xaVoice->GetState(&vs);

	info("updateBufferNew: buffersQueued=%d, playing=%d, loop=%d", vs.BuffersQueued, buffer->playing, buffer->loop);

	// Determine actual offsets
	unsigned int actualStartOffset = (offset == (unsigned int)-1) ? buffer->startLoop : offset;
	unsigned int actualEndOffset;

	if (length == (size_t)-1)
	{
		actualEndOffset = min(buffer->endLoop, buffer->endOffset);
	}
	else
	{
		actualEndOffset = actualStartOffset + (unsigned int)length;
		actualEndOffset = min(actualEndOffset, (unsigned int)buffer->size);
	}

	actualStartOffset = min(actualStartOffset, (unsigned int)buffer->size);
	actualEndOffset = min(actualEndOffset, (unsigned int)buffer->size);

	// Align offsets to frames
	actualStartOffset -= (actualStartOffset % sampleSize);
	actualEndOffset -= (actualEndOffset % sampleSize);

	if (actualEndOffset <= actualStartOffset)
	{
		info("updateBufferNew: Invalid range, using full buffer");
		actualStartOffset = 0;
		actualEndOffset = (unsigned int)buffer->size;
		actualEndOffset -= (actualEndOffset % sampleSize);
	}

	// If XAudio2 queue is getting full, add to our overflow queue instead
	const int MAX_XAUDIO_BUFFERS = 60; // Leave some margin before the 64 limit

	if (vs.BuffersQueued >= MAX_XAUDIO_BUFFERS)
	{
		info("updateBufferNew: XAudio2 queue full (%d buffers), adding to pending queue", vs.BuffersQueued);

		OPEN_segaapiBuffer_t::PendingBuffer pending;
		pending.startOffset = actualStartOffset;
		pending.endOffset = actualEndOffset;
		pending.isLoop = buffer->loop;
		pending.loopStart = buffer->startLoop - (buffer->startLoop % sampleSize);
		pending.loopEnd = min(buffer->endLoop, buffer->endOffset);
		pending.loopEnd -= (pending.loopEnd % sampleSize);

		buffer->pendingBuffers.push(pending);
		return;
	}

	// Only flush if not playing (avoid discontinuities)
	if (!buffer->playing && vs.BuffersQueued > 0)
	{
		info("updateBufferNew: Flushing %d old buffers from stopped voice", vs.BuffersQueued);
		buffer->xaVoice->FlushSourceBuffers();
	}

	unsigned int loopStart = buffer->startLoop - (buffer->startLoop % sampleSize);
	unsigned int loopEnd = min(buffer->endLoop, buffer->endOffset);
	loopEnd -= (loopEnd % sampleSize);

	// Submit using stable per-submit XAUDIO2_BUFFER context (and snapshot copy for user/mapped memory)
	submitSegment(
		buffer,
		actualStartOffset,
		actualEndOffset,
		buffer->loop,
		loopStart,
		loopEnd
	);
}

extern "C" {
	__declspec(dllexport) OPEN_SEGASTATUS SEGAAPI_CreateBuffer(OPEN_HAWOSEBUFFERCONFIG* pConfig, OPEN_HAWOSEGABUFFERCALLBACK pCallback, unsigned int dwFlags, void** phHandle)
	{
		if (phHandle == NULL || pConfig == NULL)
		{
			info("SEGAAPI_CreateBuffer: Handle: %08X, Status: OPEN_SEGAERR_BAD_POINTER", phHandle);
			return OPEN_SEGAERR_BAD_POINTER;
		}

		OPEN_segaapiBuffer_t* buffer = new OPEN_segaapiBuffer_t;

		// Initialize POD fields explicitly
		buffer->userData = nullptr;
		buffer->callback = pCallback;
		buffer->synthesizer = false;
		buffer->loop = false;
		buffer->channels = 0;
		buffer->startLoop = 0;
		buffer->endLoop = 0;
		buffer->endOffset = 0;
		buffer->sampleRate = 0;
		buffer->sampleFormat = 0;
		buffer->data = nullptr;
		buffer->size = 0;
		buffer->playing = false;
		buffer->paused = false;
		buffer->playWithSetup = false;
		buffer->ownsData = false;
		buffer->xaVoice = nullptr;
		buffer->synth = nullptr;
		buffer->region = nullptr;
		buffer->loopCtx = SubmittedCtx{};
		buffer->loopCtxActive = false;
		buffer->loopCtx.persistent = true;

		info("SEGAAPI_CreateBuffer: hHandle: %08X synth: %d, mem caller: %d, mem last: %d, mem alloc: %d, size: %d SampleRate: %d, byNumChans: %d, dwPriority: %d, dwSampleFormat: %d",
			buffer, (dwFlags & OPEN_HABUF_SYNTH_BUFFER),
			(dwFlags & OPEN_HABUF_ALLOC_USER_MEM) >> 1, (dwFlags & OPEN_HABUF_USE_MAPPED_MEM) >> 2,
			dwFlags == 0, pConfig->mapData.dwSize, pConfig->dwSampleRate, pConfig->byNumChans, pConfig->dwPriority, pConfig->dwSampleFormat);

		buffer->playing = false;
		buffer->callback = pCallback;
		buffer->synthesizer = dwFlags & OPEN_HABUF_SYNTH_BUFFER;
		buffer->sampleFormat = pConfig->dwSampleFormat;
		buffer->sampleRate = pConfig->dwSampleRate;
		buffer->channels = pConfig->byNumChans;
		buffer->userData = pConfig->hUserData;
		buffer->size = pConfig->mapData.dwSize;
		pConfig->mapData.dwOffset = 0;

		// Use buffer supplied by caller
		if (dwFlags & OPEN_HABUF_ALLOC_USER_MEM)
		{
			buffer->data = (uint8_t*)pConfig->mapData.hBufferHdr;
			buffer->ownsData = false;
		}
		// Reuse buffer
		else if (dwFlags & OPEN_HABUF_USE_MAPPED_MEM)
		{
			buffer->data = (uint8_t*)pConfig->mapData.hBufferHdr;
			buffer->ownsData = false;
		}
		// Allocate new buffer (caller will fill it later)
		else
		{
			buffer->data = (uint8_t*)malloc(buffer->size);
			buffer->ownsData = true;
		}

		pConfig->mapData.hBufferHdr = buffer->data;

		auto sampleRate = pConfig->dwSampleRate;
		auto sampleBits = (pConfig->dwSampleFormat == OPEN_HASF_SIGNED_16PCM) ? 16 : 8;
		auto channels = pConfig->byNumChans;

		buffer->xaFormat.cbSize = sizeof(WAVEFORMATEX);
		buffer->xaFormat.nAvgBytesPerSec = (sampleRate * sampleBits * channels) / 8;
		buffer->xaFormat.nSamplesPerSec = sampleRate;
		buffer->xaFormat.wBitsPerSample = sampleBits;
		buffer->xaFormat.nChannels = channels;
		buffer->xaFormat.wFormatTag = 1;
		buffer->xaFormat.nBlockAlign = (sampleBits * channels) / 8;
		buffer->xaCallback.buffer = buffer;

		CHECK_HR(g_xa2->CreateSourceVoice(&buffer->xaVoice, &buffer->xaFormat, 0, 2.0f, &buffer->xaCallback));

		buffer->xaBuffer = { 0 };

		if (buffer->synthesizer)
		{
			// Not supported
		}
		resetBuffer(buffer);

		*phHandle = buffer;

		return OPEN_SEGA_SUCCESS;
	}

	__declspec(dllexport) OPEN_SEGASTATUS SEGAAPI_SetUserData(void* hHandle, void* hUserData)
	{
		if (hHandle == NULL)
		{
			info("SEGAAPI_SetUserData: Handle: %08X, Status: OPEN_SEGAERR_BAD_HANDLE", hHandle);
			return OPEN_SEGAERR_BAD_HANDLE;
		}

		info("SEGAAPI_SetUserData: Handle: %08X UserData: %08X", hHandle, hUserData);

		OPEN_segaapiBuffer_t* buffer = (OPEN_segaapiBuffer_t*)hHandle;
		buffer->userData = hUserData;
		return OPEN_SEGA_SUCCESS;
	}

	__declspec(dllexport) void* SEGAAPI_GetUserData(void* hHandle)
	{
		if (hHandle == NULL)
		{
			return nullptr;
		}

		info("SEGAAPI_GetUserData: Handle: %08X", hHandle);

		OPEN_segaapiBuffer_t* buffer = (OPEN_segaapiBuffer_t*)hHandle;
		return buffer->userData;
	}

	static void updateRouting(OPEN_segaapiBuffer_t* buffer)
	{
		float levels[7 * 6];  // Maximum: 7 routes * 6 channels
		IXAudio2SubmixVoice* outVoices[7];

		int numRoutes = 0;

		for (int i = 0; i < /*7*/2; i++)
		{
			// Validate routing destination is within valid range
			if (buffer->sendRoutes[i] != OPEN_HA_UNUSED_PORT &&
				buffer->sendRoutes[i] >= 0 &&
				buffer->sendRoutes[i] < 6)
			{
				outVoices[numRoutes] = g_submixVoices[buffer->sendRoutes[i]];

				int levelOff = numRoutes * buffer->channels;

				for (unsigned int ch = 0; ch < buffer->channels; ch++)
				{
					levels[levelOff + ch] = 0;
				}

				// Bounds check for sendChannels
				if (buffer->sendChannels[i] >= 0 &&
					buffer->sendChannels[i] < (int)buffer->channels &&
					buffer->sendChannels[i] < 6)
				{
					float level = buffer->sendVolumes[i] * buffer->channelVolumes[buffer->sendChannels[i]];
					levels[levelOff + buffer->sendChannels[i]] = level;
				}

				++numRoutes;
			}
		}

		// can't set no routes
		if (numRoutes == 0)
		{
			info("updateRouting: No valid routes found, skipping");
			return;
		}

		XAUDIO2_SEND_DESCRIPTOR sendDescs[7];
		for (int i = 0; i < numRoutes; i++)
		{
			sendDescs[i].Flags = 0;
			sendDescs[i].pOutputVoice = outVoices[i];
		}

		XAUDIO2_VOICE_SENDS sends;
		sends.SendCount = numRoutes;
		sends.pSends = sendDescs;
		CHECK_HR(buffer->xaVoice->SetOutputVoices(&sends));

		for (int i = 0; i < numRoutes; i++)
		{
			CHECK_HR(buffer->xaVoice->SetOutputMatrix(outVoices[i], buffer->channels, 1, &levels[i * buffer->channels]));
		}
	}

	__declspec(dllexport) OPEN_SEGASTATUS SEGAAPI_UpdateBuffer(void* hHandle, unsigned int dwStartOffset, unsigned int dwLength)
	{
		if (hHandle == NULL)
		{
			info("SEGAAPI_UpdateBuffer: Handle: %08X, Status: OPEN_SEGAERR_BAD_HANDLE", hHandle);
			return OPEN_SEGAERR_BAD_HANDLE;
		}

		info("SEGAAPI_UpdateBuffer: Handle: %08X dwStartOffset: %08X, dwLength: %08X", hHandle, dwStartOffset, dwLength);

		OPEN_segaapiBuffer_t* buffer = (OPEN_segaapiBuffer_t*)hHandle;

		// Check if we have any valid routes set up before updating
		bool hasValidRoutes = false;
		for (int i = 0; i < 7; i++)
		{
			if (buffer->sendRoutes[i] != OPEN_HA_UNUSED_PORT &&
				buffer->sendRoutes[i] >= 0 &&
				buffer->sendRoutes[i] < 6)
			{
				hasValidRoutes = true;
				break;
			}
		}

		// If no valid routes, set up default stereo routing before buffer update
		if (!hasValidRoutes)
		{
			info("SEGAAPI_UpdateBuffer: No valid routes detected, setting up default stereo");
			buffer->sendRoutes[0] = OPEN_HA_FRONT_LEFT_PORT;
			buffer->sendRoutes[1] = OPEN_HA_FRONT_RIGHT_PORT;
			buffer->sendVolumes[0] = 1.0f;
			buffer->sendVolumes[1] = 1.0f;
			buffer->sendChannels[0] = 0;
			buffer->sendChannels[1] = 1;

			// Actually apply the routing configuration to XAudio2
			updateRouting(buffer);
			info("SEGAAPI_UpdateBuffer: Default routing applied");
		}

		updateBufferNew(buffer, dwStartOffset, dwLength);
		return OPEN_SEGA_SUCCESS;
	}

	__declspec(dllexport) OPEN_SEGASTATUS SEGAAPI_SetEndOffset(void* hHandle, unsigned int dwOffset)
	{
		if (hHandle == NULL)
		{
			info("SEGAAPI_SetEndOffset: Handle: %08X, Status: OPEN_SEGAERR_BAD_HANDLE", hHandle);
			return OPEN_SEGAERR_BAD_HANDLE;
		}

		info("SEGAAPI_SetEndOffset: Handle: %08X dwOffset: %08X", hHandle, dwOffset);

		OPEN_segaapiBuffer_t* buffer = (OPEN_segaapiBuffer_t*)hHandle;
		buffer->endOffset = dwOffset;
		return OPEN_SEGA_SUCCESS;
	}

	__declspec(dllexport) OPEN_SEGASTATUS SEGAAPI_SetEndLoopOffset(void* hHandle, unsigned int dwOffset)
	{
		if (hHandle == NULL)
		{
			info("SEGAAPI_SetEndLoopOffset: Handle: %08X, Status: OPEN_SEGAERR_BAD_HANDLE", hHandle);
			return OPEN_SEGAERR_BAD_HANDLE;
		}

		info("SEGAAPI_SetEndLoopOffset: Handle: %08X dwOffset: %08X", hHandle, dwOffset);

		OPEN_segaapiBuffer_t* buffer = (OPEN_segaapiBuffer_t*)hHandle;
		buffer->endLoop = dwOffset;
		return OPEN_SEGA_SUCCESS;
	}

	__declspec(dllexport) OPEN_SEGASTATUS SEGAAPI_SetStartLoopOffset(void* hHandle, unsigned int dwOffset)
	{
		if (hHandle == NULL)
		{
			info("SEGAAPI_SetStartLoopOffset: Handle: %08X, Status: OPEN_SEGAERR_BAD_HANDLE", hHandle);
			return OPEN_SEGAERR_BAD_HANDLE;
		}

		info("SEGAAPI_SetStartLoopOffset: Handle: %08X dwOffset: %08X", hHandle, dwOffset);

		OPEN_segaapiBuffer_t* buffer = (OPEN_segaapiBuffer_t*)hHandle;
		buffer->startLoop = dwOffset;
		return OPEN_SEGA_SUCCESS;
	}

	__declspec(dllexport) OPEN_SEGASTATUS SEGAAPI_SetSampleRate(void* hHandle, unsigned int dwSampleRate)
	{
		if (hHandle == NULL)
		{
			info("SEGAAPI_SetSampleRate: Handle: %08X, Status: OPEN_SEGAERR_BAD_HANDLE", hHandle);
			return OPEN_SEGAERR_BAD_HANDLE;
		}

		info("SEGAAPI_SetSampleRate: Handle: %08X dwSampleRate: %08X", hHandle, dwSampleRate);

		OPEN_segaapiBuffer_t* buffer = (OPEN_segaapiBuffer_t*)hHandle;
		buffer->sampleRate = dwSampleRate;

		defer_buffer_call(buffer, [=]()
		{
			buffer->xaVoice->SetSourceSampleRate(dwSampleRate);
		});

		return OPEN_SEGA_SUCCESS;
	}

	__declspec(dllexport) OPEN_SEGASTATUS SEGAAPI_SetLoopState(void* hHandle, int bDoContinuousLooping)
	{
		if (hHandle == NULL)
		{
			info("SEGAAPI_SetLoopState: Handle: %08X, Status: OPEN_SEGAERR_BAD_HANDLE", hHandle);
			return OPEN_SEGAERR_BAD_HANDLE;
		}

		info("SEGAAPI_SetLoopState: Handle: %08X bDoContinuousLooping: %d", hHandle, bDoContinuousLooping);

		OPEN_segaapiBuffer_t* buffer = (OPEN_segaapiBuffer_t*)hHandle;
		buffer->loop = bDoContinuousLooping;

		return OPEN_SEGA_SUCCESS;
	}

	__declspec(dllexport) OPEN_SEGASTATUS SEGAAPI_SetPlaybackPosition(void* hHandle, unsigned int dwPlaybackPos)
	{
		if (hHandle == NULL)
		{
			info("SEGAAPI_SetPlaybackPosition: Handle: %08X, Status: OPEN_SEGAERR_BAD_HANDLE", hHandle);
			return OPEN_SEGAERR_BAD_HANDLE;
		}

		info("SEGAAPI_SetPlaybackPosition: Handle: %08X dwPlaybackPos: %08X", hHandle, dwPlaybackPos);

		OPEN_segaapiBuffer_t* buffer = (OPEN_segaapiBuffer_t*)hHandle;

		if (dwPlaybackPos != 0)
		{
		}

		// XA2 TODO
		return OPEN_SEGA_SUCCESS;
	}

	__declspec(dllexport) unsigned int SEGAAPI_GetPlaybackPosition(void* hHandle)
	{
		if (hHandle == NULL)
		{
			return 0;
		}

		OPEN_segaapiBuffer_t* buffer = (OPEN_segaapiBuffer_t*)hHandle;

		if (buffer->xaVoice == NULL)
		{
			return 0;
		}

		XAUDIO2_VOICE_STATE vs;
		buffer->xaVoice->GetState(&vs);

		// Use modulo on 64-bit value to prevent overflow
		UINT64 bytePosition = (vs.SamplesPlayed * (buffer->xaFormat.wBitsPerSample / 8) * buffer->xaFormat.nChannels);
		unsigned int result = (unsigned int)(bytePosition % buffer->size);

		info("SEGAAPI_GetPlaybackPosition: Handle: %08X Samples played: %08d BitsPerSample %08d/%08d nChannels %08d bufferSize %08d Result: %08X",
			hHandle, vs.SamplesPlayed, buffer->xaFormat.wBitsPerSample, (buffer->xaFormat.wBitsPerSample / 8), buffer->xaFormat.nChannels, buffer->size, result);

		return result;
	}

	static void updateRouting(OPEN_segaapiBuffer_t* buffer);

	__declspec(dllexport) OPEN_SEGASTATUS SEGAAPI_Play(void* hHandle)
	{
		if (hHandle == NULL)
		{
			info("SEGAAPI_Play: Handle: %08X, Status: OPEN_SEGAERR_BAD_HANDLE", hHandle);
			return OPEN_SEGAERR_BAD_HANDLE;
		}

		info("SEGAAPI_Play: Handle: %08X", hHandle);

		OPEN_segaapiBuffer_t* buffer = (OPEN_segaapiBuffer_t*)hHandle;

		// Check if we have any valid routes set up
		bool hasValidRoutes = false;
		for (int i = 0; i < 7; i++)
		{
			if (buffer->sendRoutes[i] != OPEN_HA_UNUSED_PORT &&
				buffer->sendRoutes[i] >= 0 &&
				buffer->sendRoutes[i] < 6)
			{
				hasValidRoutes = true;
				break;
			}
		}

		// If no valid routes, set up default stereo routing
		if (!hasValidRoutes)
		{
			info("SEGAAPI_Play: No valid routes, setting up default stereo routing");
			buffer->sendRoutes[0] = OPEN_HA_FRONT_LEFT_PORT;
			buffer->sendRoutes[1] = OPEN_HA_FRONT_RIGHT_PORT;
			buffer->sendVolumes[0] = 1.0f;
			buffer->sendVolumes[1] = 1.0f;
			buffer->sendChannels[0] = 0;
			buffer->sendChannels[1] = 1;
		}

		updateRouting(buffer);
		updateBufferNew(buffer, (unsigned int)-1, (size_t)-1);

		buffer->playing = true;
		buffer->paused = false;

		CHECK_HR(buffer->xaVoice->Start());

		return OPEN_SEGA_SUCCESS;
	}

	__declspec(dllexport) OPEN_SEGASTATUS SEGAAPI_Stop(void* hHandle)
	{
		if (hHandle == NULL)
		{
			info("SEGAAPI_Stop: Handle: %08X, Status: OPEN_SEGAERR_BAD_HANDLE", hHandle);
			return OPEN_SEGAERR_BAD_HANDLE;
		}

		info("SEGAAPI_Stop: Handle: %08X", hHandle);

		OPEN_segaapiBuffer_t* buffer = (OPEN_segaapiBuffer_t*)hHandle;
		buffer->playing = false;
		buffer->paused = false;

		// Stop + flush to release loop ctx pointers, then free loop snapshot if any
		CHECK_HR(buffer->xaVoice->Stop());
		buffer->xaVoice->FlushSourceBuffers();
		buffer->loopCtxActive = false;
		freeOwnedAudio(buffer->loopCtx);

		return OPEN_SEGA_SUCCESS;
	}

	__declspec(dllexport) OPEN_HAWOSTATUS SEGAAPI_GetPlaybackStatus(void* hHandle)
	{
		if (hHandle == NULL)
		{
			info("SEGAAPI_GetPlaybackStatus: Handle: %08X, Status: OPEN_HAWOSTATUS_INVALID", hHandle);
			return OPEN_HAWOSTATUS_INVALID;
		}

		OPEN_segaapiBuffer_t* buffer = (OPEN_segaapiBuffer_t*)hHandle;

		if (buffer->paused)
		{
			info("SEGAAPI_GetPlaybackStatus: Handle: %08X, Status: OPEN_HAWOSTATUS_PAUSE, buffer is paused", hHandle);
			return OPEN_HAWOSTATUS_PAUSE;
		}

		XAUDIO2_VOICE_STATE vs;
		buffer->xaVoice->GetState(&vs);

		if (vs.BuffersQueued == 0)
		{
			info("SEGAAPI_GetPlaybackStatus: Handle: %08X, Status: OPEN_HAWOSTATUS_STOP, buffersqueued is 0", hHandle);
			return OPEN_HAWOSTATUS_STOP;
		}

		if (!buffer->loop && vs.SamplesPlayed >= (min(buffer->size, buffer->endOffset) / bufferSampleSize(buffer)))
		{
			info("SEGAAPI_GetPlaybackStatus: Handle: %08X, Status: OPEN_HAWOSTATUS_STOP, Loop false and samples played bigger", hHandle);
			return OPEN_HAWOSTATUS_STOP;
		}

		if (buffer->playing)
		{
			info("SEGAAPI_GetPlaybackStatus: Handle: %08X, Status: OPEN_HAWOSTATUS_ACTIVE, playing true!", hHandle);
			return OPEN_HAWOSTATUS_ACTIVE;
		}
		else
		{
			info("SEGAAPI_GetPlaybackStatus: Handle: %08X, Status: OPEN_HAWOSTATUS_STOP, Playing false!", hHandle);
			return OPEN_HAWOSTATUS_STOP;
		}
	}

	__declspec(dllexport) OPEN_SEGASTATUS SEGAAPI_SetReleaseState(void* hHandle, int bSet)
	{
		if (hHandle == NULL)
		{
			info("SEGAAPI_SetReleaseState: Handle: %08X, Status: OPEN_SEGAERR_BAD_HANDLE", hHandle);
			return OPEN_SEGAERR_BAD_HANDLE;
		}

		info("SEGAAPI_SetReleaseState: Handle: %08X bSet: %08X", hHandle, bSet);

		OPEN_segaapiBuffer_t* buffer = (OPEN_segaapiBuffer_t*)hHandle;

		if (bSet)
		{
			buffer->playing = false;
			buffer->xaVoice->Stop();
			buffer->xaVoice->FlushSourceBuffers();

			buffer->loopCtxActive = false;
			freeOwnedAudio(buffer->loopCtx);
		}

		return OPEN_SEGA_SUCCESS;
	}

	__declspec(dllexport) OPEN_SEGASTATUS SEGAAPI_DestroyBuffer(void* hHandle)
	{
		if (hHandle == NULL)
		{
			info("SEGAAPI_DestroyBuffer: Handle: %08X, Status: OPEN_SEGAERR_BAD_HANDLE", hHandle);
			return OPEN_SEGAERR_BAD_HANDLE;
		}

		info("SEGAAPI_DestroyBuffer: Handle: %08X", hHandle);

		OPEN_segaapiBuffer_t* buffer = (OPEN_segaapiBuffer_t*)hHandle;

		if (buffer->xaVoice)
		{
			// Stop/flush to ensure loop ctx is not in use, then free snapshot
			buffer->xaVoice->Stop();
			buffer->xaVoice->FlushSourceBuffers();
			buffer->loopCtxActive = false;
			freeOwnedAudio(buffer->loopCtx);

			buffer->xaVoice->DestroyVoice();
		}

		// Free synthesizer resources
		if (buffer->synth)
		{
			TSF_FREE(buffer->synth);
		}
		if (buffer->region)
		{
			delete buffer->region;
		}

		// Free audio data only if we allocated it
		if (buffer->ownsData && buffer->data)
		{
			free(buffer->data);
		}

		delete buffer;
		return OPEN_SEGA_SUCCESS;
	}

	__declspec(dllexport) int SEGAAPI_SetGlobalEAXProperty(GUID* guid, unsigned long ulProperty, void* pData, unsigned long ulDataSize)
	{
		info("SEGAAPI_SetGlobalEAXProperty:");
		return TRUE;
	}

	__declspec(dllexport) OPEN_SEGASTATUS SEGAAPI_Init(void)
	{
		info("SEGAAPI_Init");

		CoInitialize(nullptr);

		CHECK_HR(XAudio2Create(&g_xa2));

		XAUDIO2_DEBUG_CONFIGURATION cfg = { 0 };
		cfg.TraceMask = XAUDIO2_LOG_ERRORS;
		g_xa2->SetDebugConfiguration(&cfg);

		CHECK_HR(g_xa2->CreateMasteringVoice(&g_masteringVoice));

		XAUDIO2_VOICE_DETAILS vd;
		g_masteringVoice->GetVoiceDetails(&vd);

		for (auto& g_submixVoice : g_submixVoices)
		{
			CHECK_HR(g_xa2->CreateSubmixVoice(&g_submixVoice, 1, vd.InputSampleRate));
		}

		int numChannels = vd.InputChannels;

		auto setSubmixVoice = [=](OPEN_HAROUTING index, float frontLeft, float frontRight, float frontCenter, float lfe,
			float rearLeft, float rearRight)
		{
			float levelMatrix[12] = { 0 };
			levelMatrix[0] = frontLeft + rearLeft;
			levelMatrix[1] = frontRight + rearRight;

			if (numChannels == 2)
			{
				// TODO
			}

			levelMatrix[2] = lfe;

			g_submixVoices[index]->SetOutputMatrix(g_masteringVoice, 1, numChannels, levelMatrix);
		};

		setSubmixVoice(OPEN_HA_FRONT_LEFT_PORT, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
		setSubmixVoice(OPEN_HA_FRONT_RIGHT_PORT, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f);
		setSubmixVoice(OPEN_HA_FRONT_CENTER_PORT, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f);
		setSubmixVoice(OPEN_HA_REAR_LEFT_PORT, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f);
		setSubmixVoice(OPEN_HA_REAR_RIGHT_PORT, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f);
		setSubmixVoice(OPEN_HA_LFE_PORT, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f);

		return OPEN_SEGA_SUCCESS;
	}

	__declspec(dllexport) OPEN_SEGASTATUS SEGAAPI_Exit(void)
	{
		info("SEGAAPI_Exit");

		for (auto& g_submixVoice : g_submixVoices)
		{
			g_submixVoice->DestroyVoice();
		}

		return OPEN_SEGA_SUCCESS;
	}

	__declspec(dllexport) OPEN_SEGASTATUS SEGAAPI_Reset(void)
	{
		info("SEGAAPI_Reset");
		return OPEN_SEGA_SUCCESS;
	}

	__declspec(dllexport) OPEN_SEGASTATUS SEGAAPI_SetIOVolume(OPEN_HAPHYSICALIO dwPhysIO, unsigned int dwVolume)
	{
		info("SEGAAPI_SetIOVolume: dwPhysIO: %08X dwVolume: %08X", dwPhysIO, dwVolume);
		g_masteringVoice->SetVolume(dwVolume / (float)0xFFFFFFFF);
		return OPEN_SEGA_SUCCESS;
	}

	__declspec(dllexport) OPEN_SEGASTATUS SEGAAPI_SetSendRouting(void* hHandle, unsigned int dwChannel, unsigned int dwSend, OPEN_HAROUTING dwDest)
	{
		if (hHandle == NULL)
		{
			info("SEGAAPI_SetSendRouting: Handle: %08X, Status: OPEN_SEGAERR_BAD_HANDLE", hHandle);
			return OPEN_SEGAERR_BAD_HANDLE;
		}

		info("SEGAAPI_SetSendRouting: hHandle: %08X dwChannel: %08X dwSend: %08X dwDest: %08X", hHandle, dwChannel, dwSend, dwDest);

		if (dwSend >= 7)
		{
			info("SEGAAPI_SetSendRouting: Invalid send %d", dwSend);
			return OPEN_SEGAERR_BAD_PARAM;
		}

		if (dwChannel >= 6)
		{
			info("SEGAAPI_SetSendRouting: Invalid channel %d", dwChannel);
			return OPEN_SEGAERR_BAD_PARAM;
		}

		OPEN_segaapiBuffer_t* buffer = (OPEN_segaapiBuffer_t*)hHandle;
		buffer->sendRoutes[dwSend] = dwDest;
		buffer->sendChannels[dwSend] = dwChannel;

		updateRouting(buffer);
		return OPEN_SEGA_SUCCESS;
	}

	__declspec(dllexport) OPEN_SEGASTATUS SEGAAPI_SetSendLevel(void* hHandle, unsigned int dwChannel, unsigned int dwSend, unsigned int dwLevel)
	{
		if (hHandle == NULL)
		{
			info("SEGAAPI_SetSendLevel: Handle: %08X, Status: OPEN_SEGAERR_BAD_HANDLE", hHandle);
			return OPEN_SEGAERR_BAD_HANDLE;
		}

		info("SEGAAPI_SetSendLevel: hHandle: %08X dwChannel: %08X dwSend: %08X dwLevel: %08X", hHandle, dwChannel, dwSend, dwLevel);

		if (dwSend >= 7)
		{
			info("SEGAAPI_SetSendLevel: Invalid send %d", dwSend);
			return OPEN_SEGAERR_BAD_PARAM;
		}

		if (dwChannel >= 6)
		{
			info("SEGAAPI_SetSendLevel: Invalid channel %d", dwChannel);
			return OPEN_SEGAERR_BAD_PARAM;
		}

		OPEN_segaapiBuffer_t* buffer = (OPEN_segaapiBuffer_t*)hHandle;
		buffer->sendVolumes[dwSend] = dwLevel / (float)0xFFFFFFFF;
		buffer->sendChannels[dwSend] = dwChannel;

		updateRouting(buffer);
		return OPEN_SEGA_SUCCESS;
	}

	__declspec(dllexport) OPEN_SEGASTATUS SEGAAPI_SetSynthParam(OPEN_segaapiBuffer_t* hHandle, OPEN_HASYNTHPARAMSEXT param, int lPARWValue)
	{
		if (hHandle == NULL)
		{
			info("SEGAAPI_SetSynthParam: Handle: %08X, Status: OPEN_SEGAERR_BAD_HANDLE", hHandle);
			return OPEN_SEGAERR_BAD_HANDLE;
		}

		info("SEGAAPI_SetSynthParam: hHandle: %08X OPEN_HASYNTHPARAMSEXT: %08X lPARWValue: %08X", hHandle, param, lPARWValue);

		if (param >= 26)
		{
			info("SEGAAPI_SetSynthParam: Invalid param %d", param);
			return OPEN_SEGAERR_BAD_PARAM;
		}

		int mapping[26] = {
			48, 51, 8, 9, 32, 33, 34, 35, 36, 37,
			30, 31, 32, 33, 34, 35, 21, 22, 23, 24,
			5, 6, 10, 13, 7, 11
		};

		int realParam = mapping[param];

		OPEN_segaapiBuffer_t* buffer = (OPEN_segaapiBuffer_t*)hHandle;

		if (param == OPEN_HAVP_ATTENUATION)
		{
			float volume = tsf_decibelsToGain(0.0f - lPARWValue / 10.0f);

			buffer->xaVoice->SetVolume(volume);
			info("SEGAAPI_SetSynthParam: OPEN_HAVP_ATTENUATION gain: %f dB: %d", volume, lPARWValue);
		}
		else if (param == OPEN_HAVP_PITCH)
		{
			float semiTones = lPARWValue / 100.0f;
			float freqRatio = XAudio2SemitonesToFrequencyRatio(semiTones);

			buffer->xaVoice->SetFrequencyRatio(freqRatio);
			info("SEGAAPI_SetSynthParam: OPEN_HAVP_PITCH hHandle: %08X semitones: %f freqRatio: %f", hHandle, semiTones, freqRatio);
		}

		return OPEN_SEGA_SUCCESS;
	}

	__declspec(dllexport) int SEGAAPI_GetSynthParam(void* hHandle, OPEN_HASYNTHPARAMSEXT param)
	{
		if (hHandle == NULL)
		{
			info("SEGAAPI_GetSynthParam: Handle: %08X, Status: OPEN_SEGAERR_BAD_HANDLE", hHandle);
			return OPEN_SEGAERR_BAD_HANDLE;
		}

		info("SEGAAPI_GetSynthParam: hHandle: %08X OPEN_HASYNTHPARAMSEXT: %08X", hHandle, param);

		return 0;
	}

	__declspec(dllexport) OPEN_SEGASTATUS SEGAAPI_SetSynthParamMultiple(void* hHandle, unsigned int dwNumParams, OPEN_SynthParamSet* pSynthParams)
	{
		if (hHandle == NULL)
		{
			info("SEGAAPI_SetSynthParamMultiple: Handle: %08X, Status: OPEN_SEGAERR_BAD_HANDLE", hHandle);
			return OPEN_SEGAERR_BAD_HANDLE;
		}

		if (dwNumParams > 0 && pSynthParams == NULL)
		{
			info("SEGAAPI_SetSynthParamMultiple: Null params pointer with count %d", dwNumParams);
			return OPEN_SEGAERR_BAD_POINTER;
		}

		info("SEGAAPI_SetSynthParamMultiple: hHandle: %08X dwNumParams: %08X pSynthParams: %08X", hHandle, dwNumParams, pSynthParams);

		for (unsigned int i = 0; i < dwNumParams; i++)
		{
			SEGAAPI_SetSynthParam((OPEN_segaapiBuffer_t*)hHandle, pSynthParams[i].param, pSynthParams[i].lPARWValue);
		}

		return OPEN_SEGA_SUCCESS;
	}

	__declspec(dllexport) OPEN_SEGASTATUS SEGAAPI_SetChannelVolume(void* hHandle, unsigned int dwChannel, unsigned int dwVolume)
	{
		if (hHandle == NULL)
		{
			info("SEGAAPI_SetChannelVolume: Handle: %08X, Status: OPEN_SEGAERR_BAD_HANDLE", hHandle);
			return OPEN_SEGAERR_BAD_HANDLE;
		}

		info("SEGAAPI_SetChannelVolume: hHandle: %08X dwChannel: %08X dwVolume: %08X", hHandle, dwChannel, dwVolume);

		OPEN_segaapiBuffer_t* buffer = (OPEN_segaapiBuffer_t*)hHandle;

		if (dwChannel >= 6)
		{
			info("SEGAAPI_SetChannelVolume: Invalid channel %d", dwChannel);
			return OPEN_SEGAERR_BAD_PARAM;
		}

		buffer->channelVolumes[dwChannel] = dwVolume / (float)0xFFFFFFFF;
		return OPEN_SEGA_SUCCESS;
	}

	__declspec(dllexport) unsigned int SEGAAPI_GetChannelVolume(void* hHandle, unsigned int dwChannel)
	{
		if (hHandle == NULL)
		{
			info("SEGAAPI_GetChannelVolume: Handle: %08X, Status: OPEN_SEGAERR_BAD_HANDLE", hHandle);
			return 0;
		}

		info("SEGAAPI_GetChannelVolume: hHandle: %08X dwChannel: %08X", hHandle, dwChannel);

		OPEN_segaapiBuffer_t* buffer = (OPEN_segaapiBuffer_t*)hHandle;

		if (dwChannel >= 6)
		{
			info("SEGAAPI_GetChannelVolume: Invalid channel %d", dwChannel);
			return 0;
		}

		return (unsigned int)(buffer->channelVolumes[dwChannel] * 0xFFFFFFFF);
	}

	__declspec(dllexport) OPEN_SEGASTATUS SEGAAPI_Pause(void* hHandle)
	{
		if (hHandle == NULL)
		{
			info("SEGAAPI_Pause: Handle: %08X, Status: OPEN_SEGAERR_BAD_HANDLE", hHandle);
			return OPEN_SEGAERR_BAD_HANDLE;
		}

		info("SEGAAPI_Pause: hHandle: %08X", hHandle);

		OPEN_segaapiBuffer_t* buffer = (OPEN_segaapiBuffer_t*)hHandle;

		buffer->playing = false;
		buffer->paused = true;
		CHECK_HR(buffer->xaVoice->Stop());
		return OPEN_SEGA_SUCCESS;
	}

	__declspec(dllexport) OPEN_SEGASTATUS SEGAAPI_PlayWithSetup(
		void* hHandle,
		unsigned int dwNumSendRouteParams, OPEN_SendRouteParamSet* pSendRouteParams,
		unsigned int dwNumSendLevelParams, OPEN_SendLevelParamSet* pSendLevelParams,
		unsigned int dwNumVoiceParams, OPEN_VoiceParamSet* pVoiceParams,
		unsigned int dwNumSynthParams, OPEN_SynthParamSet* pSynthParams
	)
	{
		if (hHandle == NULL)
		{
			info("SEGAAPI_PlayWithSetup: Handle: %08X, Status: OPEN_SEGAERR_BAD_HANDLE", hHandle);
			return OPEN_SEGAERR_BAD_HANDLE;
		}

		info("SEGAAPI_PlayWithSetup: hHandle: %08X dwNumSendRouteParams: %d pSendRouteParams: %08X dwNumSendLevelParams: %d pSendLevelParams: %08X dwNumVoiceParams: %d pVoiceParams: %08X dwNumSynthParams: %d pSynthParams: %08X",
			hHandle, dwNumSendRouteParams, pSendRouteParams, dwNumSendLevelParams, pSendLevelParams, dwNumVoiceParams, pVoiceParams, dwNumSynthParams, pSynthParams);

		OPEN_segaapiBuffer_t* buffer = (OPEN_segaapiBuffer_t*)hHandle;
		buffer->playWithSetup = true;

		for (unsigned int i = 0; i < dwNumSendRouteParams; i++)
		{
			SEGAAPI_SetSendRouting(hHandle, pSendRouteParams[i].dwChannel, pSendRouteParams[i].dwSend, pSendRouteParams[i].dwDest);
		}

		for (unsigned int i = 0; i < dwNumSendLevelParams; i++)
		{
			SEGAAPI_SetSendLevel(hHandle, pSendLevelParams[i].dwChannel, pSendLevelParams[i].dwSend, pSendLevelParams[i].dwLevel);
		}

		unsigned int loopStart = 0;
		unsigned int loopEnd = 0;
		unsigned int loopState = 0;
		unsigned int endOffset = 0;

		for (unsigned int i = 0; i < dwNumVoiceParams; i++)
		{
			switch (pVoiceParams[i].VoiceIoctl)
			{
			case OPEN_VOICEIOCTL_SET_START_LOOP_OFFSET:
				SEGAAPI_SetStartLoopOffset(hHandle, pVoiceParams[i].dwParam1);
				loopStart = pVoiceParams[i].dwParam1;
				break;
			case OPEN_VOICEIOCTL_SET_END_LOOP_OFFSET:
				SEGAAPI_SetEndLoopOffset(hHandle, pVoiceParams[i].dwParam1);
				loopEnd = pVoiceParams[i].dwParam1;
				break;
			case OPEN_VOICEIOCTL_SET_END_OFFSET:
				SEGAAPI_SetEndOffset(hHandle, pVoiceParams[i].dwParam1);
				endOffset = pVoiceParams[i].dwParam1;
				break;
			case OPEN_VOICEIOCTL_SET_LOOP_STATE:
				SEGAAPI_SetLoopState(hHandle, pVoiceParams[i].dwParam1);
				loopState = pVoiceParams[i].dwParam1;
				break;
			case OPEN_VOICEIOCTL_SET_NOTIFICATION_POINT:
				info("Unimplemented! OPEN_VOICEIOCTL_SET_NOTIFICATION_POINT");
				break;
			case OPEN_VOICEIOCTL_CLEAR_NOTIFICATION_POINT:
				info("Unimplemented! OPEN_VOICEIOCTL_CLEAR_NOTIFICATION_POINT");
				break;
			case OPEN_VOICEIOCTL_SET_NOTIFICATION_FREQUENCY:
				info("Unimplemented! OPEN_VOICEIOCTL_SET_NOTIFICATION_FREQUENCY");
				break;
			}
		}

		info("Loopdata: hHandle: %08X, loopStart: %08X, loopEnd: %08X, endOffset: %08X, loopState: %d, size: %d",
			hHandle, loopStart, loopEnd, endOffset, loopState, (int)buffer->size);

		for (unsigned int i = 0; i < dwNumSynthParams; i++)
		{
			SEGAAPI_SetSynthParam((OPEN_segaapiBuffer_t*)hHandle, pSynthParams[i].param, pSynthParams[i].lPARWValue);
		}

		SEGAAPI_Play(hHandle);

		return OPEN_SEGA_SUCCESS;
	}

	__declspec(dllexport) OPEN_SEGASTATUS SEGAAPI_GetLastStatus(void)
	{
		info("SEGAAPI_GetLastStatus");
		return OPEN_SEGA_SUCCESS;
	}
}
#pragma optimize("", on)
