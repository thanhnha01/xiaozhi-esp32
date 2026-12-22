#ifndef STREAM_MEDIA_PLAYER_H
#define STREAM_MEDIA_PLAYER_H

#include <cstdint>
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <vector>
#include <memory>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/event_groups.h>

#include "audio_codec.h"
#include "media_view.h"
#include "media_helpers.h"

enum class StreamPlayerState {
    Idle,
    Connecting,
    Buffering,
    Playing,
    Paused,
    Stopped,
    Error
};

enum class StreamType {
    Unknown,
    Mp3Direct,
    AacDirect,
    HlsM3u8
};

class StreamMediaPlayer {
public:
    using StateChangeCallback = std::function<void(StreamPlayerState)>;

    static StreamMediaPlayer& GetInstance();

    void Initialize(AudioCodec* codec);
    // Called from the task that changes the media state.
    // The application uses this to update wake-word handling on its main task.
    void SetStateChangeCallback(StateChangeCallback callback);
    
    // Commands (thread-safe, non-blocking)
    // Resolves song/artist through the configured Cloudflare Worker's
    // /stream_pcm endpoint and plays only its /proxy_audio URL.
    bool PlayFromWorker(const std::string& song, const std::string& artist = "");
    bool Play(const std::string& url, const std::string& title = "");
    // Defer network work until the current voice response has finished. This
    // prevents an HTTPS lookup from competing with live TTS UDP packets.
    bool QueueWorkerPlayback(const std::string& song, const std::string& artist = "");
    bool QueuePlaybackUrl(const std::string& url, const std::string& title = "",
                          const std::string& lyric = "", uint32_t duration_ms = 0);
    bool StartQueuedPlayback();
    bool QueueRadioPlayback(const std::string& station_or_url, const std::string& title = "");
    bool PlayRadio(const std::string& station_or_url, const std::string& title = "");
    bool Pause();
    bool Resume();
    bool Stop();
    
    // Status
    StreamPlayerState GetState() const { return state_; }
    std::string GetStateString() const;
    std::string GetCurrentTitle() const;
    std::string GetCurrentUrl() const;
    std::string GetStatusJson() const;
    MediaView GetMediaView() const;
    bool IsBusy() const;
    bool HasQueuedPlayback() const;
    // Includes a queued request and an in-flight Worker lookup before the
    // stream task exists.
    bool HasPendingPlayback() const;

    // Hard-stop previous media on entry to voice interaction; reject further
    // media PCM immediately and allow new queued media only after idle.
    void SetVoiceInteractionActive(bool active);

private:
    StreamMediaPlayer();
    ~StreamMediaPlayer();

    AudioCodec* codec_ = nullptr;
    mutable std::mutex mutex_;
    TaskHandle_t player_task_handle_ = nullptr;
    std::atomic<StreamPlayerState> state_{StreamPlayerState::Idle};
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> pause_requested_{false};
    std::atomic<bool> voice_interaction_paused_{false};
    std::atomic<bool> worker_lookup_cancel_requested_{false};
    TaskHandle_t worker_lookup_task_handle_ = nullptr;
    bool queued_worker_lookup_ = false;
    std::string queued_song_;
    std::string queued_artist_;
    std::string queued_url_;
    std::string queued_title_;
    StateChangeCallback state_change_callback_;
    
    std::string current_url_;
    std::string current_title_;
    StreamType stream_type_ = StreamType::Unknown;
    // Reused by the decoder task to keep the audio path allocation-free once
    // a stream has started.
    std::vector<int16_t> resample_buffer_;
    std::vector<int16_t> media_chunk_;
    std::atomic<uint32_t> position_ms_{0};
    uint64_t samples_written_ = 0;
    int resample_rate_ = 0;
    double resample_phase_ = 0;
    int16_t previous_sample_ = 0;
    bool has_previous_sample_ = false;
    uint32_t last_fft_ms_ = 0;
    uint32_t duration_ms_ = 0;
    std::array<uint8_t, 8> spectrum_{};
    std::vector<media::LyricLine> lyrics_;
    std::string pending_lyric_url_;
    uint32_t pending_duration_ms_ = 0;
    bool WaitUntilPlayable();
    void FetchLyrics(const std::string& url);

    static void PlayerTaskEntry(void* arg);
    static void WorkerLookupTaskEntry(void* arg);
    void PlayerTask();
    void WorkerLookupTask(std::string song, std::string artist);
    bool StartWorkerLookupLocked(const std::string& song, const std::string& artist);
    
    bool DetectStreamType(const std::string& url);
    void SetState(StreamPlayerState state);
    bool StartStream(const std::string& url, const std::string& title);
    bool StopCurrentStream();
    void PlayDirectStream(const std::string& url);
    void PlayHlsStream(const std::string& m3u8_url);
    
    // Resample PCM from input rate/channels to 24000Hz mono
    void ResampleAndWrite(const int16_t* pcm, size_t frames, int sample_rate, int channels);
};

#endif // STREAM_MEDIA_PLAYER_H
