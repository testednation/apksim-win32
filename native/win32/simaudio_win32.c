// dev.apksim.video.SimAudio native Win32 audio output backend via winmm.dll (waveOut).
// Supports 16-bit PCM, 8-bit unsigned PCM, and 32-bit IEEE float AudioTrack output with volume/mute control.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <jni.h>

#ifndef WAVE_FORMAT_IEEE_FLOAT
#define WAVE_FORMAT_IEEE_FLOAT 0x0003
#endif

// Android AudioFormat constants
#define ENCODING_PCM_16BIT 2
#define ENCODING_PCM_8BIT  3
#define ENCODING_PCM_FLOAT 4

#define MAX_BUFFERS 16

typedef struct {
  WAVEHDR hdr;
  uint8_t *data;
  size_t cap;
  int in_flight;
} AudioBuf;

typedef struct {
  HWAVEOUT hwo;
  CRITICAL_SECTION lock;
  HANDLE done_event;
  AudioBuf bufs[MAX_BUFFERS];
  int next_buf;
  int frame_bytes;
  int playing;
  int muted;
  float volume;
  long long written_frames;
  long long pending_bytes;
  long long underruns;
  volatile LONG active_writes;
  volatile LONG released;
} WinAudioOut;

static volatile LONG g_released_under_write = 0;

static void CALLBACK wave_out_cb(HWAVEOUT hwo, UINT msg, DWORD_PTR inst, DWORD_PTR p1, DWORD_PTR p2) {
  (void)hwo;
  (void)p2;
  if (msg != WOM_DONE) return;
  WinAudioOut *o = (WinAudioOut *)inst;
  WAVEHDR *hdr = (WAVEHDR *)p1;
  if (!o || !hdr) return;
  EnterCriticalSection(&o->lock);
  if (o->pending_bytes >= (long long)hdr->dwBufferLength) {
    o->pending_bytes -= (long long)hdr->dwBufferLength;
  } else {
    o->pending_bytes = 0;
  }
  for (int i = 0; i < MAX_BUFFERS; i++) {
    if (&o->bufs[i].hdr == hdr) {
      o->bufs[i].in_flight = 0;
      break;
    }
  }
  if (o->playing && o->pending_bytes == 0) {
    o->underruns++;
  }
  LeaveCriticalSection(&o->lock);
  SetEvent(o->done_event);
}

static void apply_volume(WinAudioOut *o) {
  if (!o || !o->hwo) return;
  float v = o->muted ? 0.0f : o->volume;
  if (v < 0.0f) v = 0.0f;
  if (v > 1.0f) v = 1.0f;
  DWORD ch = (DWORD)(v * 65535.0f + 0.5f);
  if (ch > 0xFFFF) ch = 0xFFFF;
  waveOutSetVolume(o->hwo, ch | (ch << 16));
}

// Codec entry points (software Java/Android fallback when codecs are not bundled natively)
JNIEXPORT jboolean JNICALL Java_dev_apksim_video_SimAudio_nativeOpusAvailable(JNIEnv *e, jclass c) { (void)e; (void)c; return JNI_FALSE; }
JNIEXPORT jboolean JNICALL Java_dev_apksim_video_SimAudio_nativeEncoderAvailable(JNIEnv *e, jclass c) { (void)e; (void)c; return JNI_FALSE; }
JNIEXPORT jlong JNICALL Java_dev_apksim_video_SimAudio_nativeEncoderCreate(JNIEnv *e, jclass c, jint sr, jint ch, jint br) { (void)e; (void)c; (void)sr; (void)ch; (void)br; return 0; }
JNIEXPORT jint JNICALL Java_dev_apksim_video_SimAudio_nativeEncode(JNIEnv *e, jclass c, jlong enc, jobject pcm, jint off, jint fr, jboolean end, jobject out, jint cap) { (void)e; (void)c; (void)enc; (void)pcm; (void)off; (void)fr; (void)end; (void)out; (void)cap; return -1; }
JNIEXPORT void JNICALL Java_dev_apksim_video_SimAudio_nativeEncoderReset(JNIEnv *e, jclass c, jlong enc) { (void)e; (void)c; (void)enc; }
JNIEXPORT void JNICALL Java_dev_apksim_video_SimAudio_nativeEncoderRelease(JNIEnv *e, jclass c, jlong enc) { (void)e; (void)c; (void)enc; }
JNIEXPORT jlong JNICALL Java_dev_apksim_video_SimAudio_nativeDecoderCreate(JNIEnv *e, jclass c, jint co, jint sr, jint ch, jbyteArray cfg) { (void)e; (void)c; (void)co; (void)sr; (void)ch; (void)cfg; return 0; }
JNIEXPORT jint JNICALL Java_dev_apksim_video_SimAudio_nativeDecode(JNIEnv *e, jclass c, jlong dec, jobject in, jint off, jint len, jobject out, jint cap) { (void)e; (void)c; (void)dec; (void)in; (void)off; (void)len; (void)out; (void)cap; return -1; }
JNIEXPORT jint JNICALL Java_dev_apksim_video_SimAudio_nativeDecoderRate(JNIEnv *e, jclass c, jlong dec) { (void)e; (void)c; (void)dec; return 0; }
JNIEXPORT jint JNICALL Java_dev_apksim_video_SimAudio_nativeDecoderChannels(JNIEnv *e, jclass c, jlong dec) { (void)e; (void)c; (void)dec; return 0; }
JNIEXPORT jint JNICALL Java_dev_apksim_video_SimAudio_nativeSniffSbr(JNIEnv *e, jclass c, jbyteArray cfg, jobject fr, jint off, jint len) { (void)e; (void)c; (void)cfg; (void)fr; (void)off; (void)len; return 0; }
JNIEXPORT void JNICALL Java_dev_apksim_video_SimAudio_nativeDecoderReset(JNIEnv *e, jclass c, jlong dec) { (void)e; (void)c; (void)dec; }
JNIEXPORT void JNICALL Java_dev_apksim_video_SimAudio_nativeDecoderRelease(JNIEnv *e, jclass c, jlong dec) { (void)e; (void)c; (void)dec; }

JNIEXPORT jlong JNICALL Java_dev_apksim_video_SimAudio_nativeOutCreate(JNIEnv *env, jclass cls, jint sampleRate, jint channels, jint encoding, jint bufferBytes) {
  (void)env;
  (void)cls;
  (void)bufferBytes;
  if (sampleRate <= 0 || channels <= 0 || channels > 8) return 0;
  WAVEFORMATEX wfx;
  memset(&wfx, 0, sizeof(wfx));
  wfx.nChannels = (WORD)channels;
  wfx.nSamplesPerSec = (DWORD)sampleRate;
  if (encoding == ENCODING_PCM_FLOAT) {
    wfx.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    wfx.wBitsPerSample = 32;
  } else if (encoding == ENCODING_PCM_8BIT) {
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.wBitsPerSample = 8;
  } else {
    wfx.wFormatTag = WAVE_FORMAT_PCM;
    wfx.wBitsPerSample = 16;
  }
  wfx.nBlockAlign = (WORD)(wfx.nChannels * (wfx.wBitsPerSample / 8));
  wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;

  WinAudioOut *o = (WinAudioOut *)calloc(1, sizeof(WinAudioOut));
  if (!o) return 0;
  InitializeCriticalSection(&o->lock);
  o->done_event = CreateEventW(NULL, FALSE, FALSE, NULL);
  o->frame_bytes = wfx.nBlockAlign;
  o->volume = 1.0f;

  MMRESULT mr = waveOutOpen(&o->hwo, WAVE_MAPPER, &wfx, (DWORD_PTR)wave_out_cb, (DWORD_PTR)o, CALLBACK_FUNCTION);
  if (mr != MMSYSERR_NOERROR) {
    CloseHandle(o->done_event);
    DeleteCriticalSection(&o->lock);
    free(o);
    return 0;
  }
  waveOutPause(o->hwo);
  return (jlong)(uintptr_t)o;
}

JNIEXPORT jint JNICALL Java_dev_apksim_video_SimAudio_nativeOutWrite(JNIEnv *env, jclass cls, jlong handle, jobject pcm, jint offset, jint length, jboolean blocking) {
  (void)cls;
  WinAudioOut *o = (WinAudioOut *)(uintptr_t)handle;
  if (!o || !pcm || length <= 0) return 0;
  uint8_t *base = (uint8_t *)(*env)->GetDirectBufferAddress(env, pcm);
  jlong cap = (*env)->GetDirectBufferCapacity(env, pcm);
  if (!base || offset < 0 || (jlong)offset + length > cap) return 0;

  InterlockedIncrement(&o->active_writes);
  if (o->released) {
    InterlockedDecrement(&o->active_writes);
    return 0;
  }

  AudioBuf *slot = NULL;
  for (;;) {
    EnterCriticalSection(&o->lock);
    if (o->released) {
      LeaveCriticalSection(&o->lock);
      InterlockedDecrement(&o->active_writes);
      return 0;
    }
    for (int i = 0; i < MAX_BUFFERS; i++) {
      int idx = (o->next_buf + i) % MAX_BUFFERS;
      if (!o->bufs[idx].in_flight) {
        slot = &o->bufs[idx];
        o->next_buf = (idx + 1) % MAX_BUFFERS;
        slot->in_flight = 1;
        break;
      }
    }
    LeaveCriticalSection(&o->lock);
    if (slot) break;
    if (!blocking) {
      InterlockedDecrement(&o->active_writes);
      return 0;
    }
    WaitForSingleObject(o->done_event, 20);
  }

  if (slot->hdr.dwFlags & WHDR_PREPARED) {
    waveOutUnprepareHeader(o->hwo, &slot->hdr, sizeof(WAVEHDR));
  }
  if (slot->cap < (size_t)length) {
    uint8_t *nb = (uint8_t *)realloc(slot->data, (size_t)length);
    if (!nb) {
      EnterCriticalSection(&o->lock);
      slot->in_flight = 0;
      LeaveCriticalSection(&o->lock);
      InterlockedDecrement(&o->active_writes);
      return 0;
    }
    slot->data = nb;
    slot->cap = (size_t)length;
  }
  memcpy(slot->data, base + offset, (size_t)length);
  memset(&slot->hdr, 0, sizeof(WAVEHDR));
  slot->hdr.lpData = (LPSTR)slot->data;
  slot->hdr.dwBufferLength = (DWORD)length;

  EnterCriticalSection(&o->lock);
  o->pending_bytes += length;
  o->written_frames += length / (o->frame_bytes > 0 ? o->frame_bytes : 1);
  LeaveCriticalSection(&o->lock);

  waveOutPrepareHeader(o->hwo, &slot->hdr, sizeof(WAVEHDR));
  if (waveOutWrite(o->hwo, &slot->hdr, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) {
    EnterCriticalSection(&o->lock);
    slot->in_flight = 0;
    if (o->pending_bytes >= length) o->pending_bytes -= length;
    LeaveCriticalSection(&o->lock);
    InterlockedDecrement(&o->active_writes);
    return 0;
  }
  InterlockedDecrement(&o->active_writes);
  return length;
}

JNIEXPORT void JNICALL Java_dev_apksim_video_SimAudio_nativeOutPlay(JNIEnv *env, jclass cls, jlong handle, jboolean play) {
  (void)env;
  (void)cls;
  WinAudioOut *o = (WinAudioOut *)(uintptr_t)handle;
  if (!o || !o->hwo) return;
  EnterCriticalSection(&o->lock);
  o->playing = play ? 1 : 0;
  LeaveCriticalSection(&o->lock);
  if (play) waveOutRestart(o->hwo);
  else waveOutPause(o->hwo);
}

JNIEXPORT void JNICALL Java_dev_apksim_video_SimAudio_nativeOutFlush(JNIEnv *env, jclass cls, jlong handle) {
  (void)env;
  (void)cls;
  WinAudioOut *o = (WinAudioOut *)(uintptr_t)handle;
  if (!o || !o->hwo) return;
  waveOutReset(o->hwo);
  EnterCriticalSection(&o->lock);
  o->pending_bytes = 0;
  o->written_frames = 0;
  for (int i = 0; i < MAX_BUFFERS; i++) o->bufs[i].in_flight = 0;
  LeaveCriticalSection(&o->lock);
  SetEvent(o->done_event);
  if (!o->playing) waveOutPause(o->hwo);
}

JNIEXPORT jlong JNICALL Java_dev_apksim_video_SimAudio_nativeOutPlayed(JNIEnv *env, jclass cls, jlong handle) {
  (void)env;
  (void)cls;
  WinAudioOut *o = (WinAudioOut *)(uintptr_t)handle;
  if (!o || !o->hwo) return 0;
  MMTIME mmt;
  memset(&mmt, 0, sizeof(mmt));
  mmt.wType = TIME_SAMPLES;
  if (waveOutGetPosition(o->hwo, &mmt, sizeof(mmt)) == MMSYSERR_NOERROR && mmt.wType == TIME_SAMPLES) {
    return (jlong)mmt.u.sample;
  }
  EnterCriticalSection(&o->lock);
  long long played = o->written_frames - (o->pending_bytes / (o->frame_bytes > 0 ? o->frame_bytes : 1));
  LeaveCriticalSection(&o->lock);
  return played > 0 ? played : 0;
}

JNIEXPORT jlong JNICALL Java_dev_apksim_video_SimAudio_nativeOutPending(JNIEnv *env, jclass cls, jlong handle) {
  (void)env;
  (void)cls;
  WinAudioOut *o = (WinAudioOut *)(uintptr_t)handle;
  if (!o) return 0;
  EnterCriticalSection(&o->lock);
  long long p = o->pending_bytes;
  LeaveCriticalSection(&o->lock);
  return p;
}

JNIEXPORT jlong JNICALL Java_dev_apksim_video_SimAudio_nativeOutUnderruns(JNIEnv *env, jclass cls, jlong handle) {
  (void)env;
  (void)cls;
  WinAudioOut *o = (WinAudioOut *)(uintptr_t)handle;
  if (!o) return 0;
  EnterCriticalSection(&o->lock);
  long long u = o->underruns;
  LeaveCriticalSection(&o->lock);
  return u;
}

JNIEXPORT void JNICALL Java_dev_apksim_video_SimAudio_nativeOutVolume(JNIEnv *env, jclass cls, jlong handle, jfloat volume, jboolean muted) {
  (void)env;
  (void)cls;
  WinAudioOut *o = (WinAudioOut *)(uintptr_t)handle;
  if (!o) return;
  EnterCriticalSection(&o->lock);
  o->volume = volume;
  o->muted = muted ? 1 : 0;
  LeaveCriticalSection(&o->lock);
  apply_volume(o);
}

JNIEXPORT void JNICALL Java_dev_apksim_video_SimAudio_nativeOutRelease(JNIEnv *env, jclass cls, jlong handle) {
  (void)env;
  (void)cls;
  WinAudioOut *o = (WinAudioOut *)(uintptr_t)handle;
  if (!o) return;
  if (o->active_writes > 0) InterlockedIncrement(&g_released_under_write);
  InterlockedExchange(&o->released, 1);
  SetEvent(o->done_event);
  for (int i = 0; i < 50 && o->active_writes > 0; i++) Sleep(5);
  if (o->hwo) {
    waveOutReset(o->hwo);
    for (int i = 0; i < MAX_BUFFERS; i++) {
      if (o->bufs[i].hdr.dwFlags & WHDR_PREPARED) {
        waveOutUnprepareHeader(o->hwo, &o->bufs[i].hdr, sizeof(WAVEHDR));
      }
      free(o->bufs[i].data);
    }
    waveOutClose(o->hwo);
    o->hwo = NULL;
  }
  CloseHandle(o->done_event);
  DeleteCriticalSection(&o->lock);
  free(o);
}

JNIEXPORT jlong JNICALL Java_dev_apksim_video_SimAudio_nativeReleasedUnderWrite(JNIEnv *env, jclass cls) {
  (void)env;
  (void)cls;
  return (jlong)g_released_under_write;
}
