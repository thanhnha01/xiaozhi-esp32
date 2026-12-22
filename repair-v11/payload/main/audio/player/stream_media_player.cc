#include "stream_media_player.h"
#include <esp_log.h>
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <esp_heap_caps.h>
#include <cJSON.h>
#include <freertos/stream_buffer.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <iterator>
#include <new>
#include <utility>

#include "decoder/impl/esp_aac_dec.h"
#include "esp_audio_simple_dec.h"
#include "esp_audio_simple_dec_default.h"
#include "esp_audio_dec_reg.h"
#include "decoder/impl/esp_mp3_dec.h"
#include "decoder/impl/esp_flac_dec.h"
#include "decoder/impl/esp_pcm_dec.h"
#include <esp_timer.h>
#include "application.h"

#define TAG "StreamMediaPlayer"

namespace {
constexpr size_t kHttpBufferSize = 4096;
constexpr size_t kMaxHlsPlaylistSize = 4096;
constexpr size_t kDirectStreamBufferSize = 256 * 1024;
constexpr size_t kDirectStreamFallbackBufferSize = 48 * 1024;
// Start only after roughly three seconds of a 128-kbps stream are buffered.
// The Worker connection can momentarily stall while it opens its upstream
// source; the larger cushion keeps that jitter out of I2S playback.
constexpr size_t kDirectStreamStartBufferSize = 48 * 1024;
constexpr size_t kAacRingBufferSize = 32 * 1024;
constexpr size_t kAacResyncWindow = 4096;
constexpr int kMaxHttpRedirects = 5;
constexpr int kDecoderOutputSamples = 2048;
constexpr size_t kMaxWorkerResponseSize = 8 * 1024;

struct WorkerLookupRequest {
    StreamMediaPlayer* player;
    std::string song;
    std::string artist;
};

struct HttpResponseBuffer {
    std::string body;
    bool too_large = false;
};

// A direct MP3 stream must keep downloading while a previous block is being
// decoded and written to I2S. If those operations share one task, normal Wi-Fi
// jitter turns into an audible gap. The source task owns HTTP; the player task
// owns the MP3 decoder and drains this bounded PSRAM queue.
struct DirectStreamDownload {
    StreamBufferHandle_t buffer = nullptr;
    std::atomic<bool>* stop_requested = nullptr;
    std::atomic<bool>* voice_paused = nullptr;
    std::string url;
    std::atomic<bool> finished{false};
    std::atomic<bool> failed{false};
    std::atomic<size_t> bytes_received{0};
};

std::string WorkerBaseUrl() {
    std::string url = CONFIG_XIAOZHI_MEDIA_WORKER_URL;
    while (!url.empty() && url.back() == '/') {
        url.pop_back();
    }
    return url;
}

bool IsWorkerProxyUrl(const std::string& url) {
    const std::string base = WorkerBaseUrl();
    const std::string prefix = base.empty() ? "" : base + "/proxy_audio?";
    return !prefix.empty() && url.rfind(prefix, 0) == 0;
}

std::string UrlEncode(const std::string& value) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string encoded;
    encoded.reserve(value.size());
    for (unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            encoded.push_back(static_cast<char>(c));
        } else {
            encoded.push_back('%');
            encoded.push_back(kHex[c >> 4]);
            encoded.push_back(kHex[c & 0x0F]);
        }
    }
    return encoded;
}

bool ResolveWorkerProxyUrl(const cJSON* value, std::string& url) {
    if (!cJSON_IsString(value) || value->valuestring == nullptr) {
        return false;
    }
    const std::string path = value->valuestring;
    if (path.rfind("/proxy_audio?", 0) == 0) url = WorkerBaseUrl() + path;
    else url = path;
    return IsWorkerProxyUrl(url);
}

esp_err_t CollectWorkerResponse(esp_http_client_event_t* event) {
    if (event->event_id != HTTP_EVENT_ON_DATA || event->user_data == nullptr ||
        event->data == nullptr || event->data_len <= 0) {
        return ESP_OK;
    }

    auto* response = static_cast<HttpResponseBuffer*>(event->user_data);
    if (response->body.size() + event->data_len > kMaxWorkerResponseSize) {
        response->too_large = true;
        return ESP_FAIL;
    }
    response->body.append(static_cast<const char*>(event->data), event->data_len);
    return ESP_OK;
}

class EncodedRingBuffer {
public:
    explicit EncodedRingBuffer(size_t capacity) : data_(capacity) {}

    size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }

    uint8_t At(size_t offset) const {
        return data_[(head_ + offset) % data_.size()];
    }

    // Keep the newest bytes if a broken stream ever fills the bounded buffer.
    // Normal MP3 playback drains the buffer one frame at a time and never uses
    // this recovery path.
    bool Append(const uint8_t* data, size_t length) {
        bool dropped = false;
        if (length >= data_.size()) {
            data += length - data_.size();
            length = data_.size();
            Clear();
            dropped = true;
        }

        const size_t available = data_.size() - size_;
        if (length > available) {
            Consume(length - available);
            dropped = true;
        }

        const size_t tail = (head_ + size_) % data_.size();
        const size_t first = std::min(length, data_.size() - tail);
        std::memcpy(data_.data() + tail, data, first);
        if (length > first) {
            std::memcpy(data_.data(), data + first, length - first);
        }
        size_ += length;
        return !dropped;
    }

    void Consume(size_t length) {
        length = std::min(length, size_);
        head_ = (head_ + length) % data_.size();
        size_ -= length;
    }

    void Clear() {
        head_ = 0;
        size_ = 0;
    }

    void CopyTo(std::vector<uint8_t>& destination) const {
        CopyPrefixTo(destination, size_);
    }

    void CopyPrefixTo(std::vector<uint8_t>& destination, size_t length) const {
        length = std::min(length, size_);
        destination.resize(length);
        const size_t first = std::min(length, data_.size() - head_);
        std::memcpy(destination.data(), data_.data() + head_, first);
        if (length > first) {
            std::memcpy(destination.data() + first, data_.data(), length - first);
        }
    }

private:
    std::vector<uint8_t> data_;
    size_t head_ = 0;
    size_t size_ = 0;
};

bool IsAdtsSyncAt(const EncodedRingBuffer& buffer, size_t offset) {
    return offset + 2 <= buffer.size() && buffer.At(offset) == 0xFF &&
           (buffer.At(offset + 1) & 0xF6) == 0xF0;
}

size_t GetAdtsFrameLength(const EncodedRingBuffer& buffer) {
    if (buffer.size() < 7 || !IsAdtsSyncAt(buffer, 0)) {
        return 0;
    }

    const size_t header_length = (buffer.At(1) & 0x01) ? 7 : 9;
    const size_t frame_length = (static_cast<size_t>(buffer.At(3) & 0x03) << 11) |
                                (static_cast<size_t>(buffer.At(4)) << 3) |
                                ((buffer.At(5) & 0xE0) >> 5);
    return frame_length >= header_length ? frame_length : 0;
}

size_t FindAdtsSync(const EncodedRingBuffer& buffer, size_t start = 0) {
    for (size_t offset = start; offset < buffer.size(); ++offset) {
        if (IsAdtsSyncAt(buffer, offset)) {
            return offset;
        }
    }
    return SIZE_MAX;
}

bool IsHttpUrl(const std::string& url) {
    return url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0;
}

bool OpenHttpStream(esp_http_client_handle_t client, const char* description) {
    // esp_http_client updates its URL after parsing a 30x response, but its
    // open/fetch_headers API does not resend the request automatically (only
    // esp_http_client_perform does). Re-open the same handle at the updated
    // URL, bounded to avoid a redirect loop from an untrusted stream source.
    for (int redirect = 0; redirect <= kMaxHttpRedirects; ++redirect) {
        const esp_err_t err = esp_http_client_open(client, 0);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to open %s: %s", description, esp_err_to_name(err));
            return false;
        }

        esp_http_client_fetch_headers(client);
        const int status = esp_http_client_get_status_code(client);
        if (status >= 200 && status < 300) {
            return true;
        }
        if (status >= 300 && status < 400 && redirect < kMaxHttpRedirects) {
            ESP_LOGI(TAG, "%s redirected (HTTP %d), following %d/%d", description, status,
                     redirect + 1, kMaxHttpRedirects);
            esp_http_client_close(client);
            continue;
        }

        ESP_LOGE(TAG, "%s returned HTTP status: %d", description, status);
        esp_http_client_close(client);
        return false;
    }
    return false;
}

void DirectStreamDownloadTask(void* arg) {
    auto* download = static_cast<DirectStreamDownload*>(arg);
    std::vector<uint8_t> read_buffer(kHttpBufferSize);

    esp_http_client_config_t config = {};
    config.url = download->url.c_str();
    // Establishing TLS through the Worker can legitimately take several
    // seconds after an idle period. Playback remains smooth because reads are
    // decoupled from decoding by the stream buffer below; do not mistake a
    // cold connection for a failed stream.
    config.timeout_ms = 10000;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.buffer_size = kHttpBufferSize;

    esp_http_client_handle_t client = nullptr;
    for (int attempt = 1; attempt <= 3 && !download->stop_requested->load(); ++attempt) {
        while (!download->stop_requested->load() && download->voice_paused->load())
            vTaskDelay(pdMS_TO_TICKS(20));
        if (download->stop_requested->load()) break;
        client = esp_http_client_init(&config);
        if (client != nullptr && OpenHttpStream(client, "direct stream")) {
            ESP_LOGI(TAG, "Media HTTP ready (length=%lld)",
                     static_cast<long long>(esp_http_client_get_content_length(client)));
            break;
        }
        if (client != nullptr) {
            esp_http_client_cleanup(client);
            client = nullptr;
        }
        if (attempt < 3) {
            ESP_LOGW(TAG, "Direct media connection failed; retrying (%d/3)", attempt);
            vTaskDelay(pdMS_TO_TICKS(750));
        }
    }

    if (client == nullptr) {
        if (!download->stop_requested->load()) {
            ESP_LOGE(TAG, "Unable to open direct media stream after retries");
            download->failed.store(true);
        }
    } else {
        while (!download->stop_requested->load()) {
            while (!download->stop_requested->load() && download->voice_paused->load())
                vTaskDelay(pdMS_TO_TICKS(20));
            if (download->stop_requested->load()) break;
            const int read_len = esp_http_client_read(
                client, reinterpret_cast<char*>(read_buffer.data()), read_buffer.size());
            if (read_len <= 0) {
                if (read_len < 0) {
                    ESP_LOGW(TAG, "Direct media stream read failed: %d", read_len);
                    download->failed.store(true);
                }
                break;
            }

            download->bytes_received.fetch_add(static_cast<size_t>(read_len));

            size_t offset = 0;
            while (offset < static_cast<size_t>(read_len) && !download->stop_requested->load()) {
                const size_t sent = xStreamBufferSend(
                    download->buffer, read_buffer.data() + offset,
                    static_cast<size_t>(read_len) - offset, pdMS_TO_TICKS(100));
                offset += sent;
            }
        }
    }

    if (client != nullptr) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
    }
    std::vector<uint8_t>().swap(read_buffer); // vTaskDelete does not unwind C++ objects
    download->finished.store(true);
    vTaskDelete(nullptr);
}

std::string ResolveHlsUrl(const std::string& value, const std::string& base_url) {
    if (IsHttpUrl(value)) {
        return value;
    }
    const size_t scheme = base_url.find("://");
    if (scheme == std::string::npos) {
        return value;
    }
    const size_t path_start = base_url.find('/', scheme + 3);
    const std::string origin = path_start == std::string::npos ? base_url : base_url.substr(0, path_start);
    if (!value.empty() && value.front() == '/') {
        return origin + value;
    }
    const size_t slash = base_url.find_last_of('/');
    return slash == std::string::npos ? value : base_url.substr(0, slash + 1) + value;
}

struct StationPreset {
    const char* name;
    const char* url;
};

const StationPreset kRadioPresets[] = {
    // VOV Channels (HLS .m3u8 direct links)
    {"vov1", "https://stream.vovlive.vn/vovlive/vov1vov5Vietnamese.sdp_aac/chunklist_w2042642911.m3u8"},
    {"vov 1", "https://stream.vovlive.vn/vovlive/vov1vov5Vietnamese.sdp_aac/chunklist_w2042642911.m3u8"},
    {"thoi su", "https://stream.vovlive.vn/vovlive/vov1vov5Vietnamese.sdp_aac/chunklist_w2042642911.m3u8"},
    
    {"vov2", "https://stream.vovlive.vn/vovlive/vov2.sdp_aac/chunklist_w2067116957.m3u8"},
    {"vov 2", "https://stream.vovlive.vn/vovlive/vov2.sdp_aac/chunklist_w2067116957.m3u8"},
    {"van hoa", "https://stream.vovlive.vn/vovlive/vov2.sdp_aac/chunklist_w2067116957.m3u8"},

    {"vov3", "https://audio-lss.vov.vn/han/live/vov3/audio/manifest.m3u8"},
    {"vov 3", "https://audio-lss.vov.vn/han/live/vov3/audio/manifest.m3u8"},
    {"am nhac", "https://audio-lss.vov.vn/han/live/vov3/audio/manifest.m3u8"},

    {"vov5", "https://media-audio.vov.vn/vov5.sdp_aac/playlist.m3u8"},
    {"vov-gt-hn", "https://play.vovgiaothong.vn/live/gthn/playlist.m3u8"},
    {"vov-gt-hcm", "https://play.vovgiaothong.vn/live/gthcm/playlist.m3u8"},

    // SomaFM Presets from Worker
    {"groove", "https://ice1.somafm.com/groovesalad-128-mp3"},
    {"classic", "https://ice1.somafm.com/gsclassic-128-mp3"}
};

std::string ResolveStationUrl(const std::string& input) {
    if (IsHttpUrl(input)) {
        return input;
    }
    std::string lower = input;
    for (char& c : lower) c = tolower((unsigned char)c);
    for (const auto& preset : kRadioPresets) {
        if (lower == preset.name || lower.find(preset.name) != std::string::npos) {
            return preset.url;
        }
    }
    return input;
}

// Simple HLS .m3u8 parsing helper: extracts URI segments
std::vector<std::string> ParseHlsSegments(const std::string& playlist, const std::string& base_url) {
    std::vector<std::string> segments;
    size_t pos = 0;
    while (pos < playlist.length()) {
        size_t next_line = playlist.find('\n', pos);
        if (next_line == std::string::npos) next_line = playlist.length();
        std::string line = playlist.substr(pos, next_line - pos);
        // Trim \r
        if (!line.empty() && line.back() == '\r') line.pop_back();

        if (!line.empty() && line[0] != '#') {
            segments.push_back(ResolveHlsUrl(line, base_url));
        }
        pos = next_line + 1;
    }
    return segments;
}

std::string FindHlsVariantUrl(const std::string& playlist, const std::string& base_url) {
    size_t pos = 0;
    bool expect_variant_url = false;
    while (pos < playlist.length()) {
        size_t next_line = playlist.find('\n', pos);
        if (next_line == std::string::npos) next_line = playlist.length();
        std::string line = playlist.substr(pos, next_line - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (expect_variant_url && !line.empty() && line.front() != '#') {
            return ResolveHlsUrl(line, base_url);
        }
        expect_variant_url = line.rfind("#EXT-X-STREAM-INF:", 0) == 0;
        pos = next_line + 1;
    }
    return {};
}

} // namespace

StreamMediaPlayer& StreamMediaPlayer::GetInstance() {
    static StreamMediaPlayer instance;
    return instance;
}

StreamMediaPlayer::StreamMediaPlayer() = default;

StreamMediaPlayer::~StreamMediaPlayer() {
    Stop();
}

void StreamMediaPlayer::Initialize(AudioCodec* codec) {
    codec_ = codec;
}

void StreamMediaPlayer::SetStateChangeCallback(StateChangeCallback callback) {
    // Registered once during application startup, before any media task can
    // run. Keeping the callback outside the player mutex lets it schedule
    // application work without coupling the audio task to UI/state handling.
    state_change_callback_ = std::move(callback);
}

void StreamMediaPlayer::SetState(StreamPlayerState state) {
    const StreamPlayerState previous = state_.exchange(state);
    if (previous != state && state_change_callback_) {
        state_change_callback_(state);
    }
}

std::string StreamMediaPlayer::GetStateString() const {
    switch (state_.load()) {
        case StreamPlayerState::Idle: return "idle";
        case StreamPlayerState::Connecting: return "connecting";
        case StreamPlayerState::Buffering: return "buffering";
        case StreamPlayerState::Playing: return "playing";
        case StreamPlayerState::Paused: return "paused";
        case StreamPlayerState::Stopped: return "stopped";
        case StreamPlayerState::Error: return "error";
        default: return "unknown";
    }
}

std::string StreamMediaPlayer::GetCurrentTitle() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_title_;
}

std::string StreamMediaPlayer::GetCurrentUrl() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_url_;
}

std::string StreamMediaPlayer::GetStatusJson() const {
    std::lock_guard<std::mutex> lock(mutex_);
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "state", GetStateString().c_str());
    cJSON_AddStringToObject(root, "title", current_title_.c_str());
    cJSON_AddNumberToObject(root, "position_ms", position_ms_.load());
    cJSON_AddNumberToObject(root, "duration_ms", duration_ms_);
    char* json_str = cJSON_PrintUnformatted(root);
    std::string res = json_str ? json_str : "{}";
    if (json_str) free(json_str);
    cJSON_Delete(root);
    return res;
}

bool StreamMediaPlayer::IsBusy() const {
    auto st = state_.load();
    return st == StreamPlayerState::Connecting || st == StreamPlayerState::Buffering ||
           st == StreamPlayerState::Playing || st == StreamPlayerState::Paused;
}

bool StreamMediaPlayer::HasQueuedPlayback() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return queued_worker_lookup_ || !queued_url_.empty();
}

bool StreamMediaPlayer::HasPendingPlayback() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return queued_worker_lookup_ || !queued_url_.empty() || worker_lookup_task_handle_ != nullptr ||
           player_task_handle_ != nullptr || IsBusy();
}

bool StreamMediaPlayer::StartWorkerLookupLocked(const std::string& song, const std::string& artist) {
    auto* request = new (std::nothrow) WorkerLookupRequest{this, song, artist};
    if (request == nullptr) {
        ESP_LOGE(TAG, "Unable to allocate Worker music request");
        return false;
    }

    if (worker_lookup_task_handle_ != nullptr) {
        ESP_LOGW(TAG, "A Worker music lookup is already in progress");
        delete request;
        return false;
    }

    worker_lookup_cancel_requested_.store(false);
    if (xTaskCreate(WorkerLookupTaskEntry, "media_lookup", 8192, request, 2,
                    &worker_lookup_task_handle_) != pdPASS) {
        worker_lookup_task_handle_ = nullptr;
        delete request;
        ESP_LOGE(TAG, "Unable to start Worker music lookup task");
        return false;
    }
    return true;
}

bool StreamMediaPlayer::PlayFromWorker(const std::string& song, const std::string& artist) {
    if (song.empty() || WorkerBaseUrl().empty()) {
        ESP_LOGW(TAG, "Cloud media Worker is not configured");
        return false;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    return StartWorkerLookupLocked(song, artist);
}

bool StreamMediaPlayer::Play(const std::string& url, const std::string& title) {
    if (!IsWorkerProxyUrl(url)) {
        ESP_LOGW(TAG, "Rejected music URL outside configured Worker proxy");
        return false;
    }
    return StartStream(url, title);
}

bool StreamMediaPlayer::QueueWorkerPlayback(const std::string& song, const std::string& artist) {
    if (song.empty() || WorkerBaseUrl().empty()) {
        ESP_LOGW(TAG, "Cloud media Worker is not configured");
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (queued_worker_lookup_ || !queued_url_.empty() ||
        (worker_lookup_task_handle_ != nullptr && !worker_lookup_cancel_requested_.load())) {
        ESP_LOGW(TAG, "A music request is already pending");
        return false;
    }
    queued_worker_lookup_ = true;
    queued_song_ = song;
    queued_artist_ = artist;
    return true;
}

bool StreamMediaPlayer::QueuePlaybackUrl(const std::string& url, const std::string& title,
                                         const std::string& lyric, uint32_t duration_ms) {
    const auto resolved = url.rfind("/proxy_audio?",0)==0 ? WorkerBaseUrl()+url : url;
    if (!IsWorkerProxyUrl(resolved)) {
        ESP_LOGW(TAG, "Rejected music URL outside configured Worker proxy");
        return false;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (queued_worker_lookup_ || !queued_url_.empty() ||
        (worker_lookup_task_handle_ != nullptr && !worker_lookup_cancel_requested_.load())) {
        ESP_LOGW(TAG, "A music request is already pending");
        return false;
    }
    queued_url_ = resolved;
    queued_title_ = title;
    const auto lyric_url = lyric.rfind("/proxy_lyric?",0)==0 ? WorkerBaseUrl()+lyric : lyric;
    pending_lyric_url_ = lyric_url.rfind(WorkerBaseUrl()+"/proxy_lyric?",0)==0 ? lyric_url : "";
    pending_duration_ms_ = duration_ms;
    return true;
}

bool StreamMediaPlayer::StartQueuedPlayback() {
    std::string song;
    std::string artist;
    std::string url;
    std::string title;
    bool lookup = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // A new music MCP request during speech waits for idle. A wake event
        // may race with the scheduled idle callback.
        if (voice_interaction_paused_.load() || worker_lookup_task_handle_ != nullptr) return false;
        lookup = queued_worker_lookup_;
        if (!lookup && queued_url_.empty()) {
            return false;
        }
        if (player_task_handle_ != nullptr) {
            stop_requested_.store(true);
            return true; // state callback retries after the old producer releases ownership
        }
        song = std::move(queued_song_);
        artist = std::move(queued_artist_);
        url = std::move(queued_url_);
        title = std::move(queued_title_);
        queued_worker_lookup_ = false;
        if (lookup) {
            if (!StartWorkerLookupLocked(song, artist)) {
                queued_worker_lookup_ = true;
                queued_song_ = std::move(song);
                queued_artist_ = std::move(artist);
                return false;
            }
            ESP_LOGI(TAG, "Starting deferred Worker music lookup");
            return true;
        }
    }
    ESP_LOGI(TAG, "Starting deferred music stream");
    return StartStream(url, title);
}

bool StreamMediaPlayer::StartStream(const std::string& url, const std::string& title) {
    if (!IsHttpUrl(url)) return false;

    // Keep the lock while publishing the task handle. The worker task reads
    // its URL under the same lock and may otherwise finish before the handle
    // has been stored, allowing a second decoder task to start concurrently.
    std::lock_guard<std::mutex> lock(mutex_);
    if (voice_interaction_paused_.load() || player_task_handle_ != nullptr ||
        (worker_lookup_task_handle_ && worker_lookup_cancel_requested_.load())) return false;
    current_url_ = url;
    lyrics_.clear();
    spectrum_.fill(0);
    position_ms_.store(0);
    duration_ms_ = pending_duration_ms_;
    current_title_ = title.empty() ? "Stream" : title;
    stop_requested_.store(false);
    pause_requested_.store(false);
    // Start only when real conversation is inactive.
    SetState(StreamPlayerState::Connecting);

#if CONFIG_IDF_TARGET_ESP32S3 && !CONFIG_FREERTOS_UNICORE
    BaseType_t ret = xTaskCreatePinnedToCore(PlayerTaskEntry, "media_stream", 8192, this, 3, &player_task_handle_, 1);
#else
    BaseType_t ret = xTaskCreate(PlayerTaskEntry, "media_stream", 8192, this, 3, &player_task_handle_);
#endif
    if (ret != pdPASS) {
        player_task_handle_ = nullptr;
        SetState(StreamPlayerState::Error);
    }
    return ret == pdPASS;
}

bool StreamMediaPlayer::PlayRadio(const std::string& station_or_url, const std::string& title) {
    std::string resolved = ResolveStationUrl(station_or_url);
    if (!IsHttpUrl(resolved)) return false;
    ESP_LOGI(TAG, "Playing radio: %s -> %s", station_or_url.c_str(), resolved.c_str());
    return StartStream(resolved, title.empty() ? station_or_url : title);
}

bool StreamMediaPlayer::Pause() {
    if (!IsBusy()) return false;
    pause_requested_.store(true);
    SetState(StreamPlayerState::Paused);
    return true;
}

bool StreamMediaPlayer::Resume() {
    if (!IsBusy() || !pause_requested_.exchange(false)) return false;
    if (!voice_interaction_paused_.load()) SetState(StreamPlayerState::Playing);
    return true;
}

bool StreamMediaPlayer::Stop() {
    worker_lookup_cancel_requested_.store(true);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        queued_worker_lookup_ = false;
        queued_song_.clear();
        queued_artist_.clear();
        queued_url_.clear();
        queued_title_.clear();
        pending_duration_ms_ = 0;
        pending_lyric_url_.clear();
    }
    return StopCurrentStream();
}

bool StreamMediaPlayer::StopCurrentStream() {
    stop_requested_.store(true);
    std::lock_guard<std::mutex> lock(mutex_);
    // Producer owns HTTP, decoder and PSRAM until it has really exited.
    if (player_task_handle_ == nullptr) SetState(StreamPlayerState::Idle);
    else SetState(StreamPlayerState::Stopped);
    return true;
}

bool StreamMediaPlayer::QueueRadioPlayback(const std::string& station, const std::string& title) {
    const auto url = ResolveStationUrl(station);
    if (!IsHttpUrl(url)) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (queued_worker_lookup_ || !queued_url_.empty() ||
        (worker_lookup_task_handle_ && !worker_lookup_cancel_requested_.load())) return false;
    queued_url_ = url;
    queued_title_ = title.empty() ? station : title;
    pending_duration_ms_ = 0;
    pending_lyric_url_.clear();
    return true;
}

MediaView StreamMediaPlayer::GetMediaView() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return {current_title_, media::LyricAt(lyrics_, position_ms_.load()), GetStateString(),
            position_ms_.load(), duration_ms_, spectrum_};
}

bool StreamMediaPlayer::WaitUntilPlayable() {
    while (!stop_requested_.load() && (pause_requested_.load() || voice_interaction_paused_.load()))
        vTaskDelay(pdMS_TO_TICKS(20));
    return !stop_requested_.load();
}

void StreamMediaPlayer::SetVoiceInteractionActive(bool active) {
    const bool previous = voice_interaction_paused_.exchange(active);
    if (!active || previous) return;
    // TienHuyIoT-style hard stop on leaving idle. The atomic voice gate
    // rejects further PCM immediately; producer tasks own and release their
    // HTTP handles and buffers. Never wait for network I/O on the wake task.
    stop_requested_.store(true);
    worker_lookup_cancel_requested_.store(true);
    bool had_media = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Repeat under the same lock as StartStream(): wake can arrive
        // between its initial gate check and the task creation.
        stop_requested_.store(true);
        worker_lookup_cancel_requested_.store(true);
        had_media = player_task_handle_ != nullptr || worker_lookup_task_handle_ != nullptr ||
                    queued_worker_lookup_ || !queued_url_.empty();
        queued_worker_lookup_ = false;
        queued_song_.clear();
        queued_artist_.clear();
        queued_url_.clear();
        queued_title_.clear();
        pending_duration_ms_ = 0;
        pending_lyric_url_.clear();
        if (player_task_handle_ != nullptr) SetState(StreamPlayerState::Stopped);
    }
    if (had_media) ESP_LOGI(TAG, "Audio stream stopped for voice interaction (no auto-resume)");
    // New MCP media commands queued AFTER this transition are preserved and
    // start only when the conversation ends.
}

void StreamMediaPlayer::PlayerTaskEntry(void* arg) {
    auto* self = static_cast<StreamMediaPlayer*>(arg);
    self->PlayerTask();
    {
        std::lock_guard<std::mutex> lock(self->mutex_);
        self->player_task_handle_ = nullptr;
        if (self->state_.load() != StreamPlayerState::Error)
            self->SetState(StreamPlayerState::Idle);
        else if (self->state_change_callback_)
            self->state_change_callback_(StreamPlayerState::Error);
    }
    vTaskDelete(nullptr);
}

void StreamMediaPlayer::WorkerLookupTaskEntry(void* arg) {
    std::unique_ptr<WorkerLookupRequest> request(static_cast<WorkerLookupRequest*>(arg));
    request->player->WorkerLookupTask(request->song, request->artist);
    {
        std::lock_guard<std::mutex> lock(request->player->mutex_);
        request->player->worker_lookup_task_handle_ = nullptr;
    }
    // A canceled lookup may finish after idle; notify the app so waiting
    // media requests are retried instead of remaining stranded.
    if (request->player->state_change_callback_) {
        request->player->state_change_callback_(request->player->GetState());
    }
    request.reset();
    vTaskDelete(nullptr);
}

void StreamMediaPlayer::WorkerLookupTask(std::string song, std::string artist) {
    // Match xiaozhi-go: the device asks the Worker for metadata using
    // /stream_pcm, then streams only the relative /proxy_audio URL it returns.
    // No external provider URL is accepted on this path.
    while (voice_interaction_paused_.load() && !worker_lookup_cancel_requested_.load())
        vTaskDelay(pdMS_TO_TICKS(20));
    if (worker_lookup_cancel_requested_.load()) return;
    std::string endpoint = WorkerBaseUrl() + "/stream_pcm?song=" + UrlEncode(song);
    if (!artist.empty()) {
        endpoint += "&artist=" + UrlEncode(artist);
    }

    HttpResponseBuffer response;
    esp_http_client_config_t config = {};
    config.url = endpoint.c_str();
    config.method = HTTP_METHOD_GET;
    config.timeout_ms = 10000;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.event_handler = CollectWorkerResponse;
    config.user_data = &response;

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == nullptr) {
        ESP_LOGE(TAG, "Unable to create Worker HTTP client");
        return;
    }

    esp_http_client_set_header(client, "Accept", "application/json");
    if (strlen(CONFIG_XIAOZHI_MEDIA_WORKER_TOKEN) > 0) {
        std::string authorization = "Bearer ";
        authorization += CONFIG_XIAOZHI_MEDIA_WORKER_TOKEN;
        esp_http_client_set_header(client, "Authorization", authorization.c_str());
    }
    const esp_err_t err = esp_http_client_perform(client);
    const int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (err != ESP_OK || response.too_large || status < 200 || status >= 300) {
        ESP_LOGE(TAG, "Worker /stream_pcm lookup failed: err=%s status=%d", esp_err_to_name(err), status);
        return;
    }

    cJSON* root = cJSON_ParseWithLength(response.body.c_str(), response.body.size());
    const cJSON* item = root;
    if (root && !cJSON_IsString(cJSON_GetObjectItemCaseSensitive(root, "audio_url"))) {
        const auto* songs = cJSON_GetObjectItemCaseSensitive(root, "songs");
        if (cJSON_IsArray(songs)) item = cJSON_GetArrayItem(songs, 0);
    }
    const cJSON* audio_url = item ? cJSON_GetObjectItemCaseSensitive(item, "audio_url") : nullptr;
    const cJSON* title = item ? cJSON_GetObjectItemCaseSensitive(item, "title") : nullptr;
    const cJSON* artist_value = item ? cJSON_GetObjectItemCaseSensitive(item, "artist") : nullptr;
    std::string proxy_url;
    const auto* ok = root ? cJSON_GetObjectItemCaseSensitive(root, "ok") : nullptr;
    if (!root || cJSON_IsFalse(ok) || !ResolveWorkerProxyUrl(audio_url, proxy_url)) {
        ESP_LOGE(TAG, "Worker returned no valid /proxy_audio URL");
        cJSON_Delete(root);
        return;
    }
    const auto* lyric = cJSON_GetObjectItemCaseSensitive(item, "lyric_url");
    const auto* duration = cJSON_GetObjectItemCaseSensitive(item, "duration");
    std::string lyric_url = cJSON_IsString(lyric) ? lyric->valuestring : "";
    if (lyric_url.rfind("/proxy_lyric?", 0) == 0) lyric_url = WorkerBaseUrl() + lyric_url;
    if (lyric_url.rfind(WorkerBaseUrl() + "/proxy_lyric?", 0) != 0) lyric_url.clear();
    const uint32_t duration_ms = cJSON_IsNumber(duration) && duration->valuedouble > 0 &&
        duration->valuedouble < 86400 ? static_cast<uint32_t>(duration->valuedouble * 1000) : 0;
    std::string resolved_title = cJSON_IsString(title) ? title->valuestring : song;
    if (cJSON_IsString(artist_value) && artist_value->valuestring != nullptr &&
        resolved_title.find(artist_value->valuestring) == std::string::npos) {
        resolved_title += " - ";
        resolved_title += artist_value->valuestring;
    }
    if (worker_lookup_cancel_requested_.load()) {
        ESP_LOGI(TAG, "Worker music lookup was cancelled");
        cJSON_Delete(root);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (worker_lookup_cancel_requested_.load() || voice_interaction_paused_.load()) {
            cJSON_Delete(root);
            return;
        }
        pending_lyric_url_ = std::move(lyric_url);
        pending_duration_ms_ = duration_ms;
    }
    const bool started = Play(proxy_url, resolved_title);
    cJSON_Delete(root);
    if (started) {
        ESP_LOGI(TAG, "Worker resolved; stream task started: %s", resolved_title.c_str());
    } else {
        ESP_LOGE(TAG, "Worker resolved music but playback could not start");
    }
}

void StreamMediaPlayer::PlayerTask() {
    std::string url, lyrics_url;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        url = current_url_;
        lyrics_url = std::move(pending_lyric_url_);
        pending_duration_ms_ = 0;
    }
    samples_written_ = 0;
    has_previous_sample_ = false;
    resample_rate_ = 0;
    last_fft_ms_ = 0;
    if (!WaitUntilPlayable()) return;
    if (!lyrics_url.empty()) FetchLyrics(lyrics_url);
    if (stop_requested_.load()) return;
    if (url.find(".m3u8") != std::string::npos) {
        stream_type_ = StreamType::HlsM3u8;
        PlayHlsStream(url);
    } else {
        stream_type_ = StreamType::Mp3Direct;
        PlayDirectStream(url);
    }
}

void StreamMediaPlayer::FetchLyrics(const std::string& url) {
    if (url.rfind(WorkerBaseUrl() + "/proxy_lyric?", 0) != 0) return;
    esp_http_client_config_t config = {};
    config.url = url.c_str();
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.timeout_ms = 3000;
    config.disable_auto_redirect = true;
    auto client = esp_http_client_init(&config);
    if (!client) return;
    std::string lyric;
    if (esp_http_client_open(client, 0) == ESP_OK) {
        esp_http_client_fetch_headers(client);
        if (esp_http_client_get_status_code(client) == 200) {
            char buffer[1024];
            while (lyric.size() < 48 * 1024 && !stop_requested_.load() &&
                   !voice_interaction_paused_.load()) {
                int n = esp_http_client_read(client, buffer, sizeof(buffer));
                if (n <= 0) break;
                lyric.append(buffer, n);
            }
        }
        esp_http_client_close(client);
    }
    esp_http_client_cleanup(client);
    if (!lyric.empty() && lyric.front() == '{') {
        if (auto* json = cJSON_Parse(lyric.c_str())) {
            const auto* value = cJSON_GetObjectItemCaseSensitive(json, "lyric");
            if (cJSON_IsString(value)) lyric = value->valuestring;
            cJSON_Delete(json);
        }
    }
    auto parsed = media::ParseLrc(lyric);
    std::lock_guard<std::mutex> lock(mutex_);
    lyrics_ = std::move(parsed);
}

void StreamMediaPlayer::ResampleAndWrite(const int16_t* pcm, size_t frames, int sample_rate, int channels) {
    if (!codec_ || !pcm || !frames || sample_rate < 8000 || sample_rate > 192000 ||
        (channels != 1 && channels != 2) || stop_requested_.load()) return;
    const int target = codec_->output_sample_rate();
    if (target <= 0) return;
    if (resample_rate_ != sample_rate) {
        resample_rate_ = sample_rate;
        resample_phase_ = 0;
        has_previous_sample_ = false;
    }
    const double step = static_cast<double>(sample_rate) / target;
    resample_buffer_.clear();
    resample_buffer_.reserve(frames * static_cast<size_t>(target) / sample_rate + 2);
    for (size_t i = 0; i < frames; ++i) {
        const int16_t sample = channels == 1 ? pcm[i] :
            static_cast<int16_t>((static_cast<int32_t>(pcm[i*2])+pcm[i*2+1])/2);
        if (!has_previous_sample_) {
            previous_sample_ = sample;
            has_previous_sample_ = true;
            continue;
        }
        while (resample_phase_ < 1.0) {
            resample_buffer_.push_back(static_cast<int16_t>(previous_sample_ +
                resample_phase_ * (static_cast<int32_t>(sample) - previous_sample_)));
            resample_phase_ += step;
        }
        resample_phase_ -= 1.0;
        previous_sample_ = sample;
    }
    const size_t block = std::max(1, target / 100); // 10ms, limits interruption latency
    for (size_t i=0; i<resample_buffer_.size(); i+=block) {
        const size_t n = std::min(block, resample_buffer_.size()-i);
        media_chunk_.assign(resample_buffer_.begin()+i,resample_buffer_.begin()+i+n);
        do {
            if (!WaitUntilPlayable()) return;
        } while (!codec_->OutputMediaData(media_chunk_, voice_interaction_paused_, pause_requested_, stop_requested_));
        samples_written_ += n;
        const uint32_t ms = static_cast<uint32_t>(samples_written_ * 1000 / target);
        position_ms_.store(ms);
        if (ms - last_fft_ms_ >= 200 && n >= 128) {
            const auto bands = media::Spectrum(media_chunk_.data(), n);
            last_fft_ms_ = ms;
            std::lock_guard<std::mutex> lock(mutex_);
            spectrum_ = bands;
        }
    }
}

void StreamMediaPlayer::PlayDirectStream(const std::string& url) {
    ESP_LOGI(TAG, "Opening direct stream: %s", url.c_str());

    size_t stream_buffer_size = kDirectStreamBufferSize;
    uint8_t* stream_storage = static_cast<uint8_t*>(
        heap_caps_malloc(stream_buffer_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (stream_storage == nullptr) {
        // The player remains usable on boards without PSRAM, only with a
        // smaller jitter cushion.
        stream_buffer_size = kDirectStreamFallbackBufferSize;
        stream_storage = static_cast<uint8_t*>(
            heap_caps_malloc(stream_buffer_size, MALLOC_CAP_8BIT));
    }
    if (stream_storage == nullptr) {
        ESP_LOGE(TAG, "Unable to allocate the media stream buffer");
        SetState(StreamPlayerState::Error);
        return;
    }

    StaticStreamBuffer_t stream_control = {};
    StreamBufferHandle_t stream_buffer = xStreamBufferCreateStatic(
        stream_buffer_size, 1, stream_storage, &stream_control);
    if (stream_buffer == nullptr) {
        heap_caps_free(stream_storage);
        ESP_LOGE(TAG, "Unable to create the media stream queue");
        SetState(StreamPlayerState::Error);
        return;
    }

    DirectStreamDownload download = {
        .buffer = stream_buffer,
        .stop_requested = &stop_requested_,
        .voice_paused = &voice_interaction_paused_,
        .url = url,
    };
    TaskHandle_t download_task = nullptr;
#if CONFIG_IDF_TARGET_ESP32S3 && !CONFIG_FREERTOS_UNICORE
    const auto created = xTaskCreatePinnedToCore(DirectStreamDownloadTask, "media_download", 6144, &download, 3, &download_task, 0);
#else
    const auto created = xTaskCreate(DirectStreamDownloadTask, "media_download", 6144, &download, 3, &download_task);
#endif
    if (created != pdPASS || download_task == nullptr) {
        vStreamBufferDelete(stream_buffer);
        heap_caps_free(stream_storage);
        ESP_LOGE(TAG, "Unable to start the media download task");
        SetState(StreamPlayerState::Error);
        return;
    }

    SetState(StreamPlayerState::Buffering);
    const size_t start_threshold = std::min(kDirectStreamStartBufferSize, stream_buffer_size / 2);
    while (!stop_requested_.load() && !download.finished.load() &&
           xStreamBufferBytesAvailable(stream_buffer) < start_threshold) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    ESP_LOGI(TAG, "Media prebuffer: %u bytes (source_finished=%d)",
             static_cast<unsigned>(xStreamBufferBytesAvailable(stream_buffer)),
             download.finished.load());

    // The simple decoder consumes container headers and arbitrary HTTP fragments.
    // esp_audio_codec 2.5.0 is already locked by this project.
    std::vector<uint8_t> input(32 * 1024);
    size_t used = 0;
    while (used < 12 && !stop_requested_.load()) {
        used += xStreamBufferReceive(stream_buffer, input.data()+used, input.size()-used,
                                     pdMS_TO_TICKS(100));
        if (download.finished.load() && xStreamBufferBytesAvailable(stream_buffer)==0) break;
    }
    auto type = ESP_AUDIO_SIMPLE_DEC_TYPE_MP3;
    if (used >= 4 && std::memcmp(input.data(), "fLaC", 4)==0) type = ESP_AUDIO_SIMPLE_DEC_TYPE_FLAC;
    else if (used >= 12 && std::memcmp(input.data(),"RIFF",4)==0 &&
             std::memcmp(input.data()+8,"WAVE",4)==0) type = ESP_AUDIO_SIMPLE_DEC_TYPE_WAV;
    else if (used >= 2 && input[0]==0xff && (input[1]&0xf6)==0xf0)
        type = ESP_AUDIO_SIMPLE_DEC_TYPE_AAC;
    // URL extensions are useful for streams with a leading tag.
    else if (url.find(".flac") != std::string::npos) type = ESP_AUDIO_SIMPLE_DEC_TYPE_FLAC;
    else if (url.find(".wav") != std::string::npos) type = ESP_AUDIO_SIMPLE_DEC_TYPE_WAV;
    else if (url.find(".aac") != std::string::npos) type = ESP_AUDIO_SIMPLE_DEC_TYPE_AAC;
    esp_audio_simple_dec_handle_t handle = nullptr;
    esp_audio_simple_dec_cfg_t cfg = {};
    cfg.dec_type = type;
    bool failed = false;
    size_t decoded_frames = 0;
    // Register only the required decoder to avoid linking all optional codecs
    // into the 0x3f0000-byte application slot.
    esp_audio_type_t registered_type = ESP_AUDIO_TYPE_MP3;
    esp_audio_err_t reg = ESP_AUDIO_ERR_OK;
    switch (type) {
        case ESP_AUDIO_SIMPLE_DEC_TYPE_AAC:
            registered_type = ESP_AUDIO_TYPE_AAC;
            reg = esp_aac_dec_register();
            break;
        case ESP_AUDIO_SIMPLE_DEC_TYPE_FLAC:
            registered_type = ESP_AUDIO_TYPE_FLAC;
            reg = esp_flac_dec_register();
            break;
        case ESP_AUDIO_SIMPLE_DEC_TYPE_WAV:
            registered_type = ESP_AUDIO_TYPE_PCM;
            reg = esp_pcm_dec_register();
            break;
        default:
            reg = esp_mp3_dec_register();
            break;
    }
    if (reg != ESP_AUDIO_ERR_OK || esp_audio_simple_dec_register_default() != ESP_AUDIO_ERR_OK)
        failed = true;
    if (!failed && !stop_requested_.load() && used) {
        if (esp_audio_simple_dec_open(&cfg,&handle)!=ESP_AUDIO_ERR_OK || !handle) failed=true;
    }
    std::vector<uint8_t> out_buffer(8192);
    std::vector<int16_t> pcm16;
    unsigned stalled = 0;
    unsigned underruns = 0;
    if (handle) SetState((voice_interaction_paused_.load() || pause_requested_.load()) ? StreamPlayerState::Paused : StreamPlayerState::Playing);
    while (handle && !failed && !stop_requested_.load()) {
        if (!WaitUntilPlayable()) break;
        if (used < input.size() && (used < 8192 || stalled)) {
            // Do not wait on HTTP when compressed frames are already buffered.
            const size_t n=xStreamBufferReceive(stream_buffer,input.data()+used,input.size()-used,
                                                used ? 0 : pdMS_TO_TICKS(80));
            used += n;
            if (!used && !download.finished.load()) {
                if (++underruns==1 || underruns%10==0) ESP_LOGW(TAG,"Media underrun %u",underruns);
                SetState(StreamPlayerState::Buffering);
                const auto refill=std::min<size_t>(16*1024, stream_buffer_size/2);
                while (!stop_requested_.load() && !download.finished.load() &&
                       xStreamBufferBytesAvailable(stream_buffer)<refill)
                    vTaskDelay(pdMS_TO_TICKS(20));
                if (WaitUntilPlayable()) SetState(StreamPlayerState::Playing);
                continue;
            }
        }
        const bool eos = download.finished.load() && xStreamBufferBytesAvailable(stream_buffer)==0;
        if (!used) { if (eos) break; continue; }
        esp_audio_simple_dec_raw_t raw = {};
        raw.buffer=input.data(); raw.len=used; raw.eos=eos;
        raw.frame_recover=ESP_AUDIO_SIMPLE_DEC_RECOVERY_NONE;
        esp_audio_simple_dec_out_t out={};
        out.buffer=out_buffer.data(); out.len=out_buffer.size();
        const auto ret=esp_audio_simple_dec_process(handle,&raw,&out);
        if (ret==ESP_AUDIO_ERR_BUFF_NOT_ENOUGH && out.needed_size>out_buffer.size()) {
            if (out.needed_size>128*1024) { failed=true; break; }
            out_buffer.resize(out.needed_size);
            continue;
        }
        if (raw.consumed>used || out.decoded_size>out_buffer.size()) { failed=true; break; }
        bool progress=raw.consumed>0 || out.decoded_size>0;
        if (ret==ESP_AUDIO_ERR_OK && out.decoded_size) {
            esp_audio_simple_dec_info_t info={};
            if (esp_audio_simple_dec_get_info(handle,&info)!=ESP_AUDIO_ERR_OK ||
                (info.channel!=1 && info.channel!=2) || !info.sample_rate ||
                (info.bits_per_sample!=16 && info.bits_per_sample!=24 && info.bits_per_sample!=32)) {
                ESP_LOGE(TAG,"Unsupported PCM format"); failed=true; break;
            }
            const size_t bytes=info.bits_per_sample/8;
            const size_t samples=out.decoded_size/bytes;
            pcm16.resize(samples);
            // For signed LE 16/24/32-bit PCM, take the high 16 bits.
            for (size_t i=0;i<samples;++i) {
                const uint8_t* p=out_buffer.data()+i*bytes;
                pcm16[i]=static_cast<int16_t>(uint16_t(p[bytes-2])|(uint16_t(p[bytes-1])<<8));
            }
            const auto frames=samples/info.channel;
            ResampleAndWrite(pcm16.data(),frames,info.sample_rate,info.channel);
            decoded_frames+=frames;
        }
        if (raw.consumed) {
            used-=raw.consumed;
            std::memmove(input.data(),input.data()+raw.consumed,used);
        }
        if (ret!=ESP_AUDIO_ERR_OK && ret!=ESP_AUDIO_ERR_DATA_LACK &&
            ret!=ESP_AUDIO_ERR_CONTINUE) {
            ESP_LOGW(TAG,"Media decoder error %d",static_cast<int>(ret));
            failed=true; break;
        }
        if (!progress) {
            if (eos) break;
            if (used==input.size() || ++stalled>30) { failed=true; break; }
            vTaskDelay(pdMS_TO_TICKS(10));
        } else stalled=0;
    }
    const bool cancelled=stop_requested_.load();
    if (handle) esp_audio_simple_dec_close(handle);
    esp_audio_simple_dec_unregister_default();
    if (reg == ESP_AUDIO_ERR_OK) esp_audio_dec_unregister(registered_type);
    stop_requested_.store(true);
    while (!download.finished.load()) vTaskDelay(pdMS_TO_TICKS(20));
    vStreamBufferDelete(stream_buffer);
    heap_caps_free(stream_storage);
    if (!cancelled && (failed || download.failed.load() || !decoded_frames)) SetState(StreamPlayerState::Error);
    ESP_LOGI(TAG,"Media finished: frames=%u underruns=%u",static_cast<unsigned>(decoded_frames),underruns);
}

void StreamMediaPlayer::PlayHlsStream(const std::string& m3u8_url) {
    ESP_LOGI(TAG, "Starting HLS .m3u8 playback: %s", m3u8_url.c_str());

    void* aac_handle = nullptr;
    esp_aac_dec_cfg_t aac_cfg = ESP_AAC_DEC_CONFIG_DEFAULT();
    if (esp_aac_dec_open(&aac_cfg, sizeof(aac_cfg), &aac_handle) != ESP_AUDIO_ERR_OK) {
        ESP_LOGE(TAG, "Failed to open AAC decoder for HLS");
        SetState(StreamPlayerState::Error);
        return;
    }

    EncodedRingBuffer encoded_buffer(kAacRingBufferSize);
    std::vector<uint8_t> decode_buffer;
    std::vector<uint8_t> in_buffer(kHttpBufferSize);
    std::vector<int16_t> pcm_out(kDecoderOutputSamples);
    SetState(voice_interaction_paused_.load() ? StreamPlayerState::Paused
                                               : StreamPlayerState::Playing);
    std::string last_segment;
    std::string playlist_url = m3u8_url;

    auto decode_available = [&]() {
        while (!stop_requested_.load() && !encoded_buffer.empty()) {
            if (!WaitUntilPlayable()) return;
            const size_t sync_offset = FindAdtsSync(encoded_buffer);
            if (sync_offset == SIZE_MAX) {
                // An ADTS sync marker can straddle two HTTP reads. Retain the
                // final byte until the next read instead of feeding arbitrary
                // network packet data into the AAC decoder.
                if (encoded_buffer.size() > kAacResyncWindow) {
                    encoded_buffer.Consume(encoded_buffer.size() - 1);
                }
                return;
            }
            if (sync_offset > 0) {
                encoded_buffer.Consume(sync_offset);
            }

            const size_t frame_length = GetAdtsFrameLength(encoded_buffer);
            if (frame_length == 0) {
                if (encoded_buffer.size() < 7) {
                    return;
                }
                const size_t next_sync = FindAdtsSync(encoded_buffer, 1);
                if (next_sync != SIZE_MAX) {
                    encoded_buffer.Consume(next_sync);
                    continue;
                }
                if (encoded_buffer.size() > kAacResyncWindow) {
                    encoded_buffer.Consume(1);
                    continue;
                }
                return;
            }
            if (encoded_buffer.size() < frame_length) {
                // Keep a complete header and its partial frame for the next
                // segment/read. HLS chunk boundaries need not align to ADTS.
                return;
            }

            encoded_buffer.CopyTo(decode_buffer);
            esp_audio_dec_in_raw_t raw = {
                .buffer = decode_buffer.data(),
                .len = static_cast<uint32_t>(decode_buffer.size()),
                .consumed = 0,
                .frame_recover = ESP_AUDIO_DEC_RECOVERY_NONE
            };
            esp_audio_dec_out_frame_t out_frame = {
                .buffer = reinterpret_cast<uint8_t*>(pcm_out.data()),
                .len = static_cast<uint32_t>(pcm_out.size() * sizeof(int16_t)),
                .decoded_size = 0
            };
            esp_audio_dec_info_t info = {};
            const esp_audio_err_t dec_err =
                esp_aac_dec_decode(aac_handle, &raw, &out_frame, &info);
            const size_t consumed = std::min<size_t>(raw.consumed, encoded_buffer.size());

            if (dec_err == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH &&
                out_frame.needed_size > out_frame.len) {
                pcm_out.resize((out_frame.needed_size + sizeof(int16_t) - 1) /
                               sizeof(int16_t));
                continue;
            }
            if (consumed > 0) {
                encoded_buffer.Consume(consumed);
            }
            if (dec_err == ESP_AUDIO_ERR_OK && out_frame.decoded_size > 0) {
                const size_t channels = info.channel ? info.channel : 1;
                const size_t frames =
                    out_frame.decoded_size / (sizeof(int16_t) * channels);
                ResampleAndWrite(pcm_out.data(), frames,
                                 info.sample_rate ? info.sample_rate : 44100,
                                 static_cast<int>(channels));
                if (consumed == 0) {
                    return;
                }
                continue;
            }
            if (dec_err == ESP_AUDIO_ERR_DATA_LACK) {
                // Preserve every unconsumed byte across calls.
                return;
            }
            if (consumed > 0) {
                continue;
            }

            const size_t next_sync = FindAdtsSync(encoded_buffer, 1);
            if (next_sync != SIZE_MAX) {
                encoded_buffer.Consume(next_sync);
                continue;
            }
            if (encoded_buffer.size() > kAacResyncWindow) {
                encoded_buffer.Consume(1);
            }
            return;
        }
    };

    while (!stop_requested_.load()) {
        while (pause_requested_.load() || voice_interaction_paused_.load()) {
            vTaskDelay(pdMS_TO_TICKS(50));
            if (stop_requested_.load()) break;
        }
        if (stop_requested_.load()) break;
        if (state_.load() == StreamPlayerState::Paused) {
            SetState(StreamPlayerState::Playing);
        }

        // Fetch .m3u8 playlist
        esp_http_client_config_t config = {};
        config.url = playlist_url.c_str();
        config.timeout_ms = 5000;
        config.crt_bundle_attach = esp_crt_bundle_attach;
        config.buffer_size = 1024;

        esp_http_client_handle_t client = esp_http_client_init(&config);
        if (!client) break;

        if (!OpenHttpStream(client, "HLS playlist")) {
            esp_http_client_cleanup(client);
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }

        std::string playlist;
        char buf[512];
        int r = 0;
        while ((r = esp_http_client_read(client, buf, sizeof(buf) - 1)) > 0) {
            buf[r] = '\0';
            playlist += buf;
            if (playlist.size() > kMaxHlsPlaylistSize) break;
        }
        esp_http_client_close(client);
        esp_http_client_cleanup(client);

        const std::string variant_url = FindHlsVariantUrl(playlist, playlist_url);
        if (!variant_url.empty() && variant_url != playlist_url) {
            ESP_LOGI(TAG, "Selecting HLS media playlist: %s", variant_url.c_str());
            playlist_url = variant_url;
            last_segment.clear();
            continue;
        }

        auto segments = ParseHlsSegments(playlist, playlist_url);
        if (segments.empty()) {
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }

        // Continue at the segment after the last one. On initial startup use
        // the latest one for low latency; if the playlist rolled over, resume
        // from its earliest currently available segment.
        std::string next_segment;
        if (last_segment.empty()) {
            next_segment = segments.back();
        } else {
            const auto previous = std::find(segments.begin(), segments.end(), last_segment);
            if (previous != segments.end() && std::next(previous) != segments.end()) {
                next_segment = *std::next(previous);
            } else if (previous == segments.end()) {
                next_segment = segments.front();
            }
        }

        if (next_segment.empty() || next_segment == last_segment) {
            vTaskDelay(pdMS_TO_TICKS(1500));
            continue;
        }

        last_segment = next_segment;
        ESP_LOGD(TAG, "Fetching chunk: %s", next_segment.c_str());

        // Download the chunk and append it to the persistent ADTS buffer.
        config.url = next_segment.c_str();
        config.buffer_size = 2048;
        esp_http_client_handle_t chunk_client = esp_http_client_init(&config);
        if (!chunk_client) continue;

        if (OpenHttpStream(chunk_client, "HLS segment")) {
            while (!stop_requested_.load()) {
                int len = esp_http_client_read(chunk_client, reinterpret_cast<char*>(in_buffer.data()), in_buffer.size());
                if (len <= 0) break;
                if (!encoded_buffer.Append(in_buffer.data(), static_cast<size_t>(len))) {
                    ESP_LOGW(TAG, "AAC input ring buffer overflow; resynchronizing stream");
                }
                decode_available();
            }
            esp_http_client_close(chunk_client);
        }
        esp_http_client_cleanup(chunk_client);
    }

    esp_aac_dec_close(aac_handle);
    ESP_LOGI(TAG, "HLS playback stopped");
}
