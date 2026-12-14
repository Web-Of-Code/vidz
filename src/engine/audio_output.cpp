#include "engine/audio_output.h"

#include <windows.h>
#include <audioclient.h>
#include <avrt.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <limits>
#include <mutex>
#include <thread>

using Microsoft::WRL::ComPtr;

namespace {

constexpr size_t kBufferedFrames = kAudioSampleRate;     // One second ahead of the device.
constexpr size_t kPrerollFrames = kAudioSampleRate / 5;  // Enough to start without a gap.
constexpr REFERENCE_TIME kDeviceBuffer = 500000;         // 50 ms, in 100 ns units.

}  // namespace

struct AudioOutput::Impl {
  bool device_tried = false;
  ComPtr<IAudioClient> client;
  ComPtr<IAudioRenderClient> render;
  ComPtr<IAudioClock> device_clock;
  HANDLE wake = nullptr;
  UINT32 device_frames = 0;
  UINT64 device_frequency = 1;

  std::mutex mutex;
  std::condition_variable changed;
  std::deque<float> samples;
  bool decode_ended = false;
  std::atomic<bool> running{false};
  std::atomic<bool> out_of_audio{false};
  std::atomic<int64_t> silence_frames{0};
  std::array<std::atomic<float>, 2> peaks{};
  double start_seconds = 0;
  std::thread decode_thread;
  std::thread render_thread;

  void open_device();
  void decode_sequence(std::vector<timeline::AudioClip> clips, double seconds);
  void render_loop();
};

void AudioOutput::Impl::open_device() {
  ComPtr<IMMDeviceEnumerator> enumerator;
  if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) return;
  ComPtr<IMMDevice> device;
  if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &device))) return;
  ComPtr<IAudioClient> candidate;
  if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &candidate))) return;

  WAVEFORMATEX wave = {};
  wave.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
  wave.nChannels = kAudioChannels;
  wave.nSamplesPerSec = kAudioSampleRate;
  wave.wBitsPerSample = 32;
  wave.nBlockAlign = kAudioChannels * sizeof(float);
  wave.nAvgBytesPerSec = kAudioSampleRate * wave.nBlockAlign;
  // Windows converts to the device's own format, so this one format fits every device.
  const DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                      AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
  if (FAILED(candidate->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, kDeviceBuffer, 0, &wave, nullptr))) return;

  wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (FAILED(candidate->SetEventHandle(wake))) return;
  candidate->GetBufferSize(&device_frames);
  candidate->GetService(IID_PPV_ARGS(&render));
  candidate->GetService(IID_PPV_ARGS(&device_clock));
  if (!render || !device_clock) return;
  device_clock->GetFrequency(&device_frequency);
  client = candidate;
}

void AudioOutput::Impl::decode_sequence(std::vector<timeline::AudioClip> clips, double seconds) {
  AudioSequenceReader reader(std::move(clips), seconds);
  std::vector<float> buffer;
  while (running && reader.read(buffer)) {
    std::unique_lock lock(mutex);
    changed.wait(lock, [this] { return !running || samples.size() < kBufferedFrames * kAudioChannels; });
    if (!running) break;
    samples.insert(samples.end(), buffer.begin(), buffer.end());
    changed.notify_all();
  }
  std::lock_guard lock(mutex);
  decode_ended = true;
  changed.notify_all();
}

void AudioOutput::Impl::render_loop() {
  CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  DWORD task_index = 0;
  HANDLE task = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_index);
  while (running) {
    WaitForSingleObject(wake, 100);
    if (!running) break;
    UINT32 padding = 0;
    if (FAILED(client->GetCurrentPadding(&padding))) break;
    const UINT32 room = device_frames - padding;
    if (room == 0) continue;
    BYTE* buffer = nullptr;
    if (FAILED(render->GetBuffer(room, &buffer))) break;
    auto* output = reinterpret_cast<float*>(buffer);
    size_t copied = 0;
    {
      std::lock_guard lock(mutex);
      copied = std::min<size_t>(room, samples.size() / kAudioChannels);
      std::copy_n(samples.begin(), copied * kAudioChannels, output);
      samples.erase(samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(copied * kAudioChannels));
      if (samples.empty() && decode_ended) out_of_audio = true;
    }
    changed.notify_all();
    for (size_t c = 0; c < kAudioChannels; ++c) {
      float peak = 0;
      for (size_t i = 0; i < copied; ++i) peak = std::max(peak, std::abs(output[i * kAudioChannels + c]));
      float seen = peaks[c].load();
      while (peak > seen && !peaks[c].compare_exchange_weak(seen, peak)) {
      }
    }
    if (copied < room) {
      std::fill(output + copied * kAudioChannels, output + static_cast<size_t>(room) * kAudioChannels, 0.0f);
      // Silence advances the device clock but not the timeline, so subtract it.
      silence_frames += static_cast<int64_t>(room - copied);
    }
    render->ReleaseBuffer(room, 0);
  }
  if (task) AvRevertMmThreadCharacteristics(task);
  CoUninitialize();
}

AudioOutput::AudioOutput() : impl_(std::make_unique<Impl>()) {}

AudioOutput::~AudioOutput() {
  stop();
  if (impl_->wake) CloseHandle(impl_->wake);
}

// Opening the device takes a moment, so it waits until something first plays.
bool AudioOutput::available() const {
  if (!impl_->device_tried) {
    impl_->device_tried = true;
    impl_->open_device();
  }
  return impl_->client != nullptr;
}

void AudioOutput::start(std::vector<timeline::AudioClip> clips, double seconds) {
  stop();
  if (!available()) return;
  Impl& impl = *impl_;
  impl.running = true;
  impl.out_of_audio = false;
  impl.silence_frames = 0;
  impl.decode_ended = false;
  impl.start_seconds = seconds;
  impl.samples.clear();
  impl.decode_thread = std::thread([&impl, clips = std::move(clips), seconds]() mutable {
    impl.decode_sequence(std::move(clips), seconds);
  });
  {
    // Fill first, so that the clock starts on real sound rather than silence.
    std::unique_lock lock(impl.mutex);
    impl.changed.wait(lock, [&impl] { return impl.samples.size() >= kPrerollFrames * kAudioChannels || impl.decode_ended; });
  }
  impl.render_thread = std::thread([&impl] { impl.render_loop(); });
  impl.client->Start();
}

void AudioOutput::stop() {
  Impl& impl = *impl_;
  if (!impl.running) return;
  impl.running = false;
  impl.changed.notify_all();
  SetEvent(impl.wake);
  impl.decode_thread.join();
  impl.render_thread.join();
  impl.client->Stop();
  impl.client->Reset();
}

double AudioOutput::clock() const {
  const Impl& impl = *impl_;
  if (!impl.running || impl.out_of_audio) return std::numeric_limits<double>::quiet_NaN();
  UINT64 position = 0;
  if (FAILED(impl.device_clock->GetPosition(&position, nullptr))) return std::numeric_limits<double>::quiet_NaN();
  const double heard = static_cast<double>(position) / static_cast<double>(impl.device_frequency) -
                       static_cast<double>(impl.silence_frames.load()) / kAudioSampleRate;
  return impl.start_seconds + std::max(0.0, heard);
}

std::array<float, 2> AudioOutput::take_peaks() {
  return {impl_->peaks[0].exchange(0.0f), impl_->peaks[1].exchange(0.0f)};
}
