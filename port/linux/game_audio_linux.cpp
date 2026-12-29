// [linux-port] Standard headers first (before _WIN32 is defined by the
// shim prefix), so libstdc++ filesystem keeps its POSIX path format.
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib> // environment switch for metadata-only traces
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <unordered_map>
#include <vector>
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <SDL.h> // [linux-port] SDL2 audio output replaces waveOut

#include "game_audio_win32.h"
#include "cost_span.h"
#include "mods_runtime.h" // MODS: immutable samples

#include "core/byte_reader.h"
#include "core/retail_string_hash.h"
#include "format/wave_bank.h"
#include "format/sound_alias.h"

namespace {
constexpr std::uint32_t kRate = 48000;
constexpr std::size_t kFrames = 960;
using openusm::format::WaveBankEntry;
using openusm::format::WavePcm;
namespace mixing = openusm::world::sound;
using openusm::world::Point;

struct Entry {
    std::size_t bank = 0, offset = 0;
    WaveBankEntry metadata;
};
struct Voice {
    std::uint64_t key = 0;       // bank and requested hash
    std::uint64_t owner = 0;     // hold(): the caller's key
    std::shared_ptr<const WavePcm> sample;
    // Non-null only on the game thread, before a cold sample is ready.
    // Entries are immutable after index() and outlive waiting voices.
    const Entry* waiting = nullptr;
    double frame = 0;
    float volume = 1, pan = 0, pitch = 1;  // of the instance
    float source_volume = 1, source_pitch = 1;  // wave times alias
    mixing::Range range;
    mixing::Group group = mixing::Group::Sfx;
    mixing::Pool pool = mixing::Pool::Resident2d;
    std::uint32_t wave = 0;
    bool spatial = false, placed = false, priority = false;
    Point position{};
    AudioLayer layer = AudioLayer::Effect;
    bool loop = false;
    // A voice without a hardware voice: out of range, or refused by its pool.
    bool sounding = false;
    int retries = 0;
    // A per-voice fade multiplier moving toward fade_target at fade_rate per
    // second; a fade to 0 that reaches it removes the voice.
    float fade = 1, fade_target = 1, fade_rate = 0;
    bool done = false;
    std::uint32_t speaker = 0;  // say(): the actor whose line this is
    float left = -1, right = -1;  // the gain at the end of the last block

    float seconds() const {
        if (waiting) {
            // Same final partial-block clamp as decode_wave_ima.
            const auto& info = waiting->metadata;
            const auto frames = std::min<std::uint64_t>(info.frames,
                static_cast<std::uint64_t>(info.bytes)*2/(info.channels == 3 ? 2u : 1u));
            return static_cast<float>(frames)/mixing::voice_rate(static_cast<float>(info.rate)*source_pitch);
        }
        return static_cast<float>(sample->samples.size()/sample->channels)/
            mixing::voice_rate(static_cast<float>(sample->rate)*source_pitch);
    }
};

// Diagnostic tap (--audio-wav): the mix before the silent-mode mute, plus the
// level of every WBK volume group. It never changes what the device receives.
struct Recorder {
    std::ofstream file;
    std::uint32_t bytes = 0;
    std::uint64_t blocks = 0, clipped = 0;
    double sum = 0;
    float peak = 0;
    std::array<std::array<float,kFrames*2>,8> bus{};
    std::array<double,8> sums{};
    std::array<float,8> peaks{};
    std::array<std::uint64_t,8> active{};
    std::array<bool,8> used{};

    void header() {
        const auto u32 = [&](std::uint32_t value) { file.write(reinterpret_cast<const char*>(&value),4); };
        const auto u16 = [&](std::uint16_t value) { file.write(reinterpret_cast<const char*>(&value),2); };
        file.seekp(0);
        file.write("RIFF",4); u32(36+bytes); file.write("WAVEfmt ",8); u32(16);
        u16(1); u16(2); u32(kRate); u32(kRate*4); u16(4); u16(16);
        file.write("data",4); u32(bytes);
        file.seekp(0,std::ios::end);
    }
    void open(const std::filesystem::path& path) {
        file.open(path,std::ios::binary);
        if (file) header();
    }
    void block(const std::array<float,kFrames*2>& mixed) {
        if (!file) return;
        std::array<std::int16_t,kFrames*2> pcm{};
        for (std::size_t i = 0; i < mixed.size(); ++i) {
            clipped += std::abs(mixed[i]) > 32767.0f;
            peak = std::max(peak,std::abs(mixed[i]));
            sum += static_cast<double>(mixed[i])*static_cast<double>(mixed[i]);
            pcm[i] = static_cast<std::int16_t>(std::clamp(mixed[i],-32768.0f,32767.0f));
        }
        for (std::size_t g = 0; g < bus.size(); ++g) {
            if (!used[g]) continue;
            for (const float value : bus[g]) {
                sums[g] += static_cast<double>(value)*static_cast<double>(value);
                peaks[g] = std::max(peaks[g],std::abs(value));
            }
            ++active[g];
            bus[g].fill(0);
            used[g] = false;
        }
        ++blocks;
        // Stop at 20 minutes: a WAV is a sample of a run, not a log of it.
        if (bytes > kRate*4u*1200u) return;
        file.write(reinterpret_cast<const char*>(pcm.data()),sizeof(pcm));
        bytes += static_cast<std::uint32_t>(sizeof(pcm));
    }
    void close() {
        if (!file.is_open()) return;
        header();
        file.close();
        const auto db = [](double value) { return value > 0 ? 20*std::log10(value/32768) : -120.0; };
        const auto rms = [](double total, std::uint64_t count) {
            return count ? std::sqrt(total/(static_cast<double>(count)*static_cast<double>(kFrames)*2)) : 0.0; };
        const double seconds = static_cast<double>(blocks)*static_cast<double>(kFrames)/kRate;
        std::printf("AUDIO_LEVEL group=MIX seconds=%.1f rms_db=%.1f peak_db=%.1f clipped_samples=%llu\n",
                    seconds,db(rms(sum,blocks)),db(static_cast<double>(peak)),static_cast<unsigned long long>(clipped));
        for (std::size_t g = 0; g < bus.size(); ++g)
            if (active[g])
                std::printf("AUDIO_LEVEL group=%s seconds=%.1f rms_db=%.1f peak_db=%.1f\n",mixing::group_name(static_cast<mixing::Group>(g)),
                            static_cast<double>(active[g])*static_cast<double>(kFrames)/kRate,
                            db(rms(sums[g],active[g])),db(static_cast<double>(peaks[g])));
        std::fflush(stdout);
    }
};

struct Lock {
    explicit Lock(CRITICAL_SECTION& target) : section(target) { EnterCriticalSection(&section); }
    ~Lock() { LeaveCriticalSection(&section); }
    CRITICAL_SECTION& section;
};
}

struct GameAudio::State {
    struct Buffer {
        WAVEHDR header{};
        std::array<std::int16_t,kFrames*2> samples{};
        bool prepared = false;
    };

    State() { InitializeCriticalSection(&mutex); }
    ~State() {
        if (silent && queued) std::printf("CITY_SOUND_ASYNC queued=%zu submitted=%zu cancelled=%zu failed=%zu pending=%zu\n",
            queued,delivered,cancelled,failed,queued-delivered-cancelled-failed);
        if (quit) SetEvent(quit);
        if (thread) {
            WaitForSingleObject(thread,INFINITE);
            CloseHandle(thread);
        }
        if (device) { // [linux-port] SDL2 device (stored in the HWAVEOUT slot)
            SDL_CloseAudioDevice(static_cast<SDL_AudioDeviceID>(reinterpret_cast<std::uintptr_t>(device)));
            device = nullptr;
        }
        recorder.close();
        if (changed) CloseHandle(changed);
        if (quit) CloseHandle(quit);
        DeleteCriticalSection(&mutex);
    }

    std::vector<std::filesystem::path> banks;
    std::vector<std::uint32_t> bank_actors;
    std::unordered_map<std::uint32_t,std::vector<Entry>> entries;
    openusm::format::SoundAliases aliases;
    std::unordered_map<std::uint64_t,std::shared_ptr<const WavePcm>> cache;
    std::vector<Voice> voices;
    std::array<Buffer,4> buffers;
    mutable CRITICAL_SECTION mutex;
    HWAVEOUT device = nullptr;
    HANDLE quit = nullptr, changed = nullptr, thread = nullptr;
    bool paused = false, silent = false;
    float pause_gain = 1;
    mixing::Listener listener;
    float sound_gain = 1, music_gain = 1, master = 1;
    std::atomic<std::uint32_t> audible{0};
    std::size_t clips_decoded = 0;
    Recorder recorder;
#include "mods_audio.inl" // MODS: choose user music on the music layer only
#include "audio_probe.inl" // opt-in diagnostic for hidden tests

    void index(const std::filesystem::path& root) {
        using namespace openusm::format;
        std::error_code error;
        std::vector<std::filesystem::path> files;
        for (std::filesystem::recursive_directory_iterator it(root,error), end; it != end && !error; it.increment(error))
            if (it->path().extension().string() == ".WBK") files.push_back(it->path());
        // 0x798190 scans the bank slots in order and the first bank that holds
        // the wave wins. The STREAMS_* banks own slots 0..7, before the level,
        // hero, movie and mission banks. The rest needs no order: of the 290
        // waves that several banks share, 285 are byte-identical in all of them
        // and the other five are the G4 trailers and one movie track.
        const auto shared = [](const auto& path) { return path.filename().wstring().rfind(L"STREAMS_",0) == 0; };
        std::sort(files.begin(),files.end(),[&](const auto& a, const auto& b) {
            return shared(a) != shared(b) ? shared(a) : a < b;
        });
        for (const auto& file : files) {
            std::ifstream input(file,std::ios::binary | std::ios::ate);
            const auto length = input.tellg();
            if (length < 0 || static_cast<std::uint64_t>(length) > std::numeric_limits<std::size_t>::max()) continue;
            const auto file_size = static_cast<std::size_t>(length);
            input.seekg(0);
            std::array<std::uint8_t,0x100> prefix{};
            if (!input.read(reinterpret_cast<char*>(prefix.data()),prefix.size())) continue;
            const auto header = openusm::ByteReader(prefix.data(),prefix.size()).u32_at(0x10);
            if (!header || *header < kWaveBankHeaderSizeMin || *header > kWaveBankHeaderSizeCap || *header > file_size)
                continue;
            std::vector<std::uint8_t> metadata(*header);
            input.seekg(0);
            if (!input.read(reinterpret_cast<char*>(metadata.data()),static_cast<std::streamsize>(metadata.size()))) continue;
            auto bank = parse_wave_bank(metadata);
            if (!bank) continue;
            const auto bank_id = banks.size();
            banks.push_back(file);
            auto stem = file.stem().string();
            if (stem.size() > 3 && stem.compare(stem.size()-3,3,"_EN") == 0) stem.resize(stem.size()-3);
            bank_actors.push_back(openusm::retail_hash(stem));
            for (auto& entry : bank->entries) {
                const auto offset = wave_bank_file_offset(bank->header,entry,file_size);
                if (offset) entries[entry.hash].push_back(Entry{bank_id,*offset,std::move(entry)});
            }
        }
        // Sound/pc and packs/pc are siblings under the install's Data root.
        std::ifstream game(root.parent_path().parent_path()/"packs/pc/GAME.PCPACK", // [linux-port] narrow path
                           std::ios::binary | std::ios::ate);
        const std::streamoff length = game.tellg();
        if (length > 0 && length <= std::numeric_limits<std::streamsize>::max() &&
            static_cast<std::uint64_t>(length) <= std::numeric_limits<std::size_t>::max()) {
            std::vector<std::uint8_t> image(static_cast<std::size_t>(length));
            if (game.seekg(0).read(reinterpret_cast<char*>(image.data()),static_cast<std::streamsize>(length))) {
                auto db = SoundAliases::from_pack(image.data(),image.size());
                if (db) aliases = std::move(*db);
            }
        }
        std::printf("AUDIO_WBK banks=%zu unique_sounds=%zu aliases=%zu\n",
                    banks.size(),entries.size(),aliases.rows().size());
        if (aliases.rows().empty()) std::fputs("Missing or invalid GLOBAL sound alias table\n",stderr);
    }

    // The actor only names the bank in the trace: see the order in index().
    const Entry* select(std::uint32_t hash, std::uint32_t actor) const {
        const auto found = entries.find(hash);
        if (found == entries.end()) return nullptr;
        if (actor) for (const auto& entry : found->second)
            if (bank_actors[entry.bank] == actor) return &entry;
        return &found->second.front();
    }

    static std::shared_ptr<const WavePcm> read_wave(const std::filesystem::path& bank, const Entry& entry) {
        std::ifstream input(bank,std::ios::binary);
        if (!input.seekg(static_cast<std::streamoff>(entry.offset))) return {};
        std::vector<std::uint8_t> bytes(entry.metadata.bytes);
        if (!input.read(reinterpret_cast<char*>(bytes.data()),static_cast<std::streamsize>(bytes.size()))) return {};
        auto decoded = openusm::format::decode_wave_ima(entry.metadata,bytes.data(),bytes.size());
        if (!decoded) return {};
        return std::make_shared<const WavePcm>(std::move(*decoded));
    }
    static std::uint64_t wave_key(const Entry& entry) {
        return (static_cast<std::uint64_t>(entry.bank)<<32) | entry.metadata.hash;
    }
    // One wave a worker decodes; load() takes it.
    struct Fetch {
        std::filesystem::path bank;
        Entry entry;
        std::shared_ptr<const WavePcm> result;
        std::atomic<bool> finished{false};
        PTP_WORK work = nullptr;
        Fetch(std::filesystem::path file, Entry wave) : bank(std::move(file)), entry(std::move(wave)) {}
        Fetch(const Fetch&) = delete;
        Fetch& operator=(const Fetch&) = delete;
        ~Fetch() {
            if (!work) return;
            WaitForThreadpoolWorkCallbacks(work,FALSE);
            CloseThreadpoolWork(work);
        }
        static void CALLBACK callback(PTP_CALLBACK_INSTANCE, void* context, PTP_WORK) {
            auto& job = *static_cast<Fetch*>(context);
            try { job.result = read_wave(job.bank,job.entry); } catch (...) {}  // load() tries again
            job.finished.store(true,std::memory_order_release);
        }
    };
    // One ambient bed can restart on both sides of a cut; the segment track
    // belongs only to its voice once played. Neither occupies the short cache.
    struct Preload {
        std::uint64_t key = 0;
        std::unique_ptr<Fetch> job;
        std::shared_ptr<const WavePcm> retained;
        bool retired = false;
    };
    Preload bed, arrival_bed, scene;
    std::array<Preload,32> cues;
    auto preloads() noexcept {
        std::array<Preload*,3+std::tuple_size_v<decltype(cues)>> slots{&bed,&arrival_bed,&scene};
        for (std::size_t i=0; i<cues.size(); ++i) slots[3+i]=&cues[i];
        return slots;
    }

    std::unordered_map<std::uint64_t,std::unique_ptr<Fetch>> fetches;
    bool fetch(const Entry& entry) {
        const auto key = wave_key(entry);
        if (cache.count(key)) return true;
        auto& job = fetches[key];
        if (!job) {
            job = std::make_unique<Fetch>(banks[entry.bank],entry);
            job->work = CreateThreadpoolWork(&Fetch::callback,job.get(),nullptr);
            if (!job->work) {
                fetches.erase(key);
                return true;
            }
            SubmitThreadpoolWork(job->work);
        }
        return job->finished.load(std::memory_order_acquire);
    }

    std::shared_ptr<const WavePcm> load(const Entry& entry, bool allow_read = true) {
        const auto key = wave_key(entry);
        const auto cached = cache.find(key);
        if (cached != cache.end()) return cached->second;
        // An immediate loop can share a wave with a pending one-shot.
        // Keep that result until pump_city, even when the short cache is full.
        const auto shared = pending.find(key);
        if (shared != pending.end() && shared->second.ready) return shared->second.ready;
        std::shared_ptr<const WavePcm> result;
        if (const auto job = fetches.find(key); job != fetches.end()) {
            WaitForThreadpoolWorkCallbacks(job->second->work,FALSE);
            result = std::move(job->second->result);
            fetches.erase(job);
        }
        if (!result && allow_read) {
            if (bed.retained && bed.key == key) return bed.retained;
            for (auto* slot : preloads()) {
                if (slot->retired || slot->key != key || !slot->job) continue;
                const CostSpan wait("sound_wait");
                auto job = std::move(slot->job);
                if (!job->finished.load(std::memory_order_acquire))
                    WaitForThreadpoolWorkCallbacks(job->work,FALSE);
                result = std::move(job->result);
                if (result && std::getenv("OPENUSM_TEST_CPU_TRACE"))
                    std::printf("TEST_SOUND_HIT wave=%08X bytes=%u\n",entry.metadata.hash,entry.metadata.bytes);
                if (slot == &bed) slot->retained = result;
                if (result) break;
            }
        }
        if (!result && allow_read) {
            const CostSpan io("sound_read");
            static const bool trace = std::getenv("OPENUSM_TEST_CPU_TRACE") != nullptr;
            const auto started = trace ? GetTickCount64() : 0;
            result = read_wave(banks[entry.bank],entry);
            if (trace) {
                const auto elapsed = GetTickCount64()-started;
                if (elapsed > 16) std::printf("TEST_SLOW_WAVE wave=%08X bank=%zu bytes=%u ms=%llu\n",
                    entry.metadata.hash,entry.bank,entry.metadata.bytes,static_cast<unsigned long long>(elapsed));
            }
        }
        if (!result) return {};
        ++clips_decoded;
        if (shared != pending.end()) shared->second.ready = result;
        // Cache short effects and dialogue. Music and cutscene tracks belong
        // to the playing voice and release their memory when it stops.
        if (result->samples.size() <= 480000 && cache.size() < 128) cache.emplace(key,result);
        return result;
    }

    // Fetch is shared with the existing track preloader. Only the main
    // thread touches these requests. The mixer only sees finished voices.
    struct Pending {
        const Entry* entry = nullptr;
        std::shared_ptr<const WavePcm> ready;
        std::vector<Voice> requests;
    };
    std::unordered_map<std::uint64_t,Pending> pending;
    bool stream_city = false;
    std::size_t queued = 0, delivered = 0, cancelled = 0, failed = 0;

    void submit_city(Voice voice) {
        if (voice.waiting) {
            const auto& entry = *voice.waiting;
            auto& item = pending[wave_key(entry)];
            item.entry = &entry;
            item.requests.push_back(std::move(voice));
            ++queued;
            if (!item.ready) fetch(entry);
            return;
        }
        const Lock hold(mutex);
        voices.push_back(std::move(voice));
    }
    void cancel_city(std::uint32_t speaker = 0) {
        // Reap the worker later. A cancelled speaker never comes back,
        // and an interruption or scene exit never joins a disk read.
        for (auto& item : pending) {
            auto& list = item.second.requests;
            const auto before = list.size();
            list.erase(std::remove_if(list.begin(),list.end(),[&](const Voice& v) {
                return !speaker || v.speaker == speaker;
            }),list.end());
            cancelled += before-list.size();
        }
    }
    void pump_city() {
        if (pending.empty()) return;
        const CostSpan pump("sound_ready");
        unsigned budget = 24;
        for (auto it = pending.begin(); it != pending.end() && budget;) {
            auto& item = it->second;
            const auto work = fetches.find(it->first);
            if (work != fetches.end() && !work->second->finished.load(std::memory_order_acquire)) {
                ++it;
                continue;
            }
            auto sample = load(*item.entry,false);
            if (!sample || sample->samples.empty()) {
                failed += item.requests.size();
            } else if (!item.requests.empty()) {
                const Lock hold(mutex);
                const auto count = std::min<std::size_t>(budget,item.requests.size());
                for (std::size_t i = 0; i < count; ++i) {
                    auto& voice = item.requests[i];
                    voice.sample = sample;
                    voice.waiting = nullptr;
                    voices.push_back(std::move(voice));
                    ++delivered;
                    --budget;
                }
                if (count < item.requests.size()) {
                    item.requests.erase(item.requests.begin(),item.requests.begin()+static_cast<std::ptrdiff_t>(count));
                    break;
                }
            }
            it = pending.erase(it);
        }
    }

    bool open(bool silent_output) {
        silent = silent_output;
        changed = CreateEventW(nullptr,FALSE,FALSE,nullptr);
        quit = CreateEventW(nullptr,TRUE,FALSE,nullptr);
        if (!changed || !quit) return false;
        // [linux-port] SDL2 queued-audio output instead of waveOut.
        SDL_AudioSpec want{};
        want.freq = int(kRate);
        want.format = AUDIO_S16SYS;
        want.channels = 2;
        want.samples = Uint16(kFrames);
        want.callback = nullptr;
        SDL_AudioSpec have{};
        const SDL_AudioDeviceID sdl_device = SDL_OpenAudioDevice(nullptr,0,&want,&have,0);
        if (!sdl_device || have.freq != int(kRate) || have.channels != 2) {
            std::printf("AUDIO_DEVICE unavailable=%s\n", sdl_device ? "unsupported format" : SDL_GetError());
            if (sdl_device) SDL_CloseAudioDevice(sdl_device);
            return false;
        }
        device = reinterpret_cast<HWAVEOUT>(static_cast<std::uintptr_t>(sdl_device));
        SDL_PauseAudioDevice(sdl_device,0);
        for (auto& buffer : buffers) {
            buffer.header.lpData = reinterpret_cast<LPSTR>(buffer.samples.data());
            buffer.header.dwBufferLength = static_cast<DWORD>(sizeof(buffer.samples));
            buffer.prepared = true; // [linux-port] no waveOut header to prepare
        }
        thread = CreateThread(nullptr,0,run,this,0,nullptr);
        std::printf("AUDIO_DEVICE ready=%d rate=%u stereo=1\n",thread != nullptr,kRate);
        return thread != nullptr;
    }

    static DWORD WINAPI run(void* context) {
        // [linux-port] Mix into SDL's queue, pacing by queued bytes instead
        // of WHDR_INQUEUE buffer ownership.
        auto& state = *static_cast<State*>(context);
        const HANDLE waits[]{state.quit,state.changed};
        const auto sdl_device = static_cast<SDL_AudioDeviceID>(reinterpret_cast<std::uintptr_t>(state.device));
        const std::size_t chunk_bytes = sizeof(state.buffers[0].samples);
        do {
            while (SDL_GetQueuedAudioSize(sdl_device) > 4*chunk_bytes) {
                if (WaitForMultipleObjects(2,waits,FALSE,1) == WAIT_OBJECT_0) return 0;
            }
            std::array<std::int16_t,kFrames*2> chunk{};
            const bool nonzero = state.mix(chunk);
            if (SDL_QueueAudio(sdl_device,chunk.data(),Uint32(chunk_bytes)) == 0 && nonzero)
                ++state.audible;
        } while (WaitForMultipleObjects(2,waits,FALSE,20) != WAIT_OBJECT_0);
        return 0;
    }

    // Voices that keep going under the pause menu.
    static bool survives_pause(const Voice& voice) {
        return voice.layer == AudioLayer::Scene || voice.layer == AudioLayer::Interface || voice.layer == AudioLayer::Collector || // MODS: bonus player
               !mixing::pauses_with_menu(voice.group);
    }
    bool stopped(const Voice& voice) const { return paused && pause_gain <= 0 && !survives_pause(voice); }

    // 0x79B7E0: a hardware voice for `voices[index]`, taking a weaker one's.
    bool admit(std::size_t index) {
        // A single private slot preserves script-visible music and its playback clock.
        if (voices[index].layer==AudioLayer::Playlist) {
            voices[index].sounding=true;
            return true;
        }
        std::vector<mixing::PoolVoice> used;
        std::vector<std::size_t> owners;
        for (std::size_t i = 0; i < voices.size(); ++i) {
            if (i == index || !voices[i].sounding || voices[i].done || voices[i].layer==AudioLayer::Playlist) continue;
            used.push_back({voices[i].pool,voices[i].wave,voices[i].priority});
            owners.push_back(i);
        }
        auto& voice = voices[index];
        const auto result = mixing::admit(used.data(),used.size(),{voice.pool,voice.wave,voice.priority});
        if (!result.admitted) return false;
        if (result.victim) {
            auto& victim = voices[owners[*result.victim]];
            victim.sounding = false;
            victim.retries = mixing::kRetryFrames;
            victim.done = !victim.loop;
        }
        voice.sounding = true;
        voice.left = voice.right = -1;
        return true;
    }

    float distance(const Voice& voice) const {
        if (!voice.spatial || !voice.placed) return 0;
        const auto& p = voice.position;
        const auto& l = listener.position;
        return std::sqrt((p[0]-l[0])*(p[0]-l[0])+(p[1]-l[1])*(p[1]-l[1])+(p[2]-l[2])*(p[2]-l[2]));
    }

    // Range and pools, once per block. A block is 20 ms: about one retail
    // sound frame, which the 15 retries count.
    void schedule() {
        for (std::size_t i = 0; i < voices.size(); ++i) {
            auto& voice = voices[i];
            if (voice.done || stopped(voice)) continue;
            const float range = distance(voice);
            const bool heard = !voice.spatial || (voice.loop
                ? mixing::loop_keeps_voice(voice.sounding,range,voice.range.far_distance)
                : mixing::audible(range,voice.range.far_distance));
            if (!heard) {
                if (!voice.loop) voice.done = true;
                voice.sounding = false;
                voice.frame = 0;
            } else if (!voice.sounding && !admit(i) && !voice.loop && !voice.priority && --voice.retries <= 0) {
                voice.done = true;
            }
        }
    }

    float level(const Voice& voice, const mixing::Playing& active) const {
        // The two ambient beds are exempt from the duck (0x551C20).
        float gain = voice.volume*voice.source_volume*voice.fade*
            (mixing::is_music_slider(voice.group) ? music_gain : sound_gain)*master*
            mixing::duck(active,voice.group,voice.layer == AudioLayer::Ambience);
        if (!survives_pause(voice)) gain *= pause_gain;
        return mixing::voice_gain(gain);
    }

    bool mix(std::array<std::int16_t,kFrames*2>& output) {
        std::array<float,kFrames*2> mixed{};
        const float block_seconds = static_cast<float>(kFrames)/static_cast<float>(kRate);
        const Lock hold(mutex);
        pause_gain = paused ? std::max(0.0f,pause_gain-block_seconds/mixing::kPauseFadeOut)
                            : std::min(1.0f,pause_gain+block_seconds/mixing::kPauseFadeIn);
        schedule();
        mixing::Playing active;
        for (const auto& voice : voices) {
            if (!voice.sounding || voice.done || stopped(voice)) continue;
            active.scene |= voice.group == mixing::Group::Scene;
            active.movie |= voice.group == mixing::Group::Movie;
            active.cinematic |= voice.group == mixing::Group::Cinematic;
        }
        const bool custom=std::any_of(voices.begin(),voices.end(),[](const Voice& v) {
            return v.layer==AudioLayer::Playlist && v.sounding && !v.done;
        });
        for (auto& voice : voices) {
            if (!voice.sounding || voice.done || stopped(voice)) continue;
            const auto& clip = *voice.sample;
            const auto frames = clip.samples.size()/clip.channels;
            const auto rate = static_cast<double>(mixing::voice_rate(
                static_cast<float>(clip.rate)*voice.pitch*voice.source_pitch))/kRate;
            const float gain = custom && voice.layer==AudioLayer::Music ? 0.0f : level(voice,active);
            mixing::StereoGain target{gain*(1-std::max(0.0f,voice.pan)),gain*(1+std::min(0.0f,voice.pan))};
            if (voice.spatial) {
                target = voice.placed ? mixing::spatial_gain(listener,voice.position,voice.range)
                                      : mixing::pan_gain(0);
                target.left *= gain;
                target.right *= gain;
            }
            // Move the gain across the block: a step every 20 ms would click.
            if (voice.left < 0) voice.left = target.left, voice.right = target.right;
            const float left_step = (target.left-voice.left)/static_cast<float>(kFrames);
            const float right_step = (target.right-voice.right)/static_cast<float>(kFrames);
            float left = voice.left, right = voice.right;
            voice.left = target.left;
            voice.right = target.right;
            for (std::size_t i = 0; i < kFrames; ++i, left += left_step, right += right_step) {
                if (voice.frame >= static_cast<double>(frames)) {
                    if (!voice.loop) break;
                    voice.frame = std::fmod(voice.frame,static_cast<double>(frames));
                }
                const auto a = static_cast<std::size_t>(voice.frame);
                const auto b = std::min(a+1,frames-1);
                const auto fraction = static_cast<float>(voice.frame-static_cast<double>(a));
                const auto sample = [&](unsigned channel) {
                    const float first = clip.samples[a*clip.channels+channel];
                    const float next = clip.samples[b*clip.channels+channel];
                    return first+(next-first)*fraction;
                };
                const float l = sample(0)*left, r = sample(clip.channels-1)*right;
                mixed[i*2] += l;
                mixed[i*2+1] += r;
                if (recorder.file.is_open()) {
                    const auto bus = static_cast<std::size_t>(voice.group);
                    recorder.bus[bus][i*2] += l;
                    recorder.bus[bus][i*2+1] += r;
                    recorder.used[bus] = true;
                }
                voice.frame += rate;
            }
            if (voice.fade_rate == 0) continue;
            const float step = voice.fade_rate*block_seconds;
            voice.fade = step > 0 ? std::min(voice.fade_target,voice.fade+step) : std::max(voice.fade_target,voice.fade+step);
            if (voice.fade == voice.fade_target) {
                voice.fade_rate = 0;
                voice.done = voice.fade_target <= 0;
            }
        }
        voices.erase(std::remove_if(voices.begin(),voices.end(),[](const auto& voice) {
            return voice.done ||
                (!voice.loop && voice.frame >= static_cast<double>(voice.sample->samples.size()/voice.sample->channels));
        }),voices.end());
        recorder.block(mixed);
        bool nonzero = false;
        for (std::size_t i = 0; i < mixed.size(); ++i) {
            const auto sample = static_cast<std::int16_t>(std::clamp(mixed[i],-32768.0f,32767.0f));
            nonzero |= sample != 0;
            output[i] = silent ? 0 : sample;
        }
        return nonzero;
    }

    // 0x520490: the wave itself, else the alias that names one. The alias
    // multiplies volume and pitch and replaces the wave's distances (0x5516D0).
    enum class Read { Immediate, City, Duration };
    std::optional<Voice> prepare(std::uint32_t hash, std::uint32_t actor, bool replace_effect=true,
                                 Read mode = Read::Immediate) { // MODS: alias metadata stays intact
        const auto* entry = select(hash,actor);
        const auto* alias = aliases.lookup(hash,entry != nullptr);
        if (alias) entry = select(alias->wave,actor);
        trace_audio_request(hash,alias,entry); // trace failed requests too
        if (!entry) return std::nullopt;
        const auto& metadata = entry->metadata;
        Voice voice;
        // A looping voice retains the requested alias, not just its sample.
        voice.key = (static_cast<std::uint64_t>(entry->bank)<<32) | hash;
        // MODS: select by requested alias before decoding the original. The
        // bank, priority, gain, spatial range, pitch and loop flags remain.
        if (replace_effect) {
            const auto data=openusm::mods::snapshot();
            const auto it=data->sounds.find(hash);
            if (it!=data->sounds.end()) {
                const auto bank=openusm::mods::lower(banks[entry->bank].stem().u8string());
                for (auto p=it->second.rbegin();p!=it->second.rend();++p)
                    if (p->first.empty() || p->first==bank) { voice.sample=p->second; break; }
            }
        }
        const bool replaced=!!voice.sample;
        if (!replaced) {
            if (!metadata.rate || !metadata.frames || !metadata.bytes) return std::nullopt;
            const auto key = wave_key(*entry);
            if (mode == Read::Duration) voice.waiting = entry;
            else if (mode == Read::City && stream_city && !cache.count(key)) {
                const auto it = pending.find(key);
                if (it == pending.end() ? pending.size() >= 96 : it->second.requests.size() >= 32) return std::nullopt;
                voice.waiting = entry;
            } else voice.sample = load(*entry);
        }
        if (!voice.waiting && (!voice.sample || voice.sample->samples.empty())) return std::nullopt;
        voice.source_volume = metadata.parameters.volume*(alias ? alias->volume : 1);
        voice.source_pitch = metadata.parameters.pitch*(alias ? alias->pitch : 1);
        voice.range = alias ? mixing::Range{alias->near_distance,alias->far_distance}
                            : mixing::Range{metadata.parameters.near_distance,metadata.parameters.far_distance};
        voice.group = mixing::group_from_name(metadata.group).value_or(mixing::Group::Sfx);
        const auto channels = voice.waiting ? (metadata.channels == 3 ? 2u : 1u) : voice.sample->channels;
        voice.pool = mixing::pool_of(metadata.flags,channels,metadata.rate);
        voice.wave = metadata.hash;
        voice.spatial = (metadata.flags & mixing::kWave3d) != 0;
        voice.priority = (metadata.flags & mixing::kWavePriority) != 0;
        voice.retries = mixing::kRetryFrames;
        voice.loop = (metadata.flags & mixing::kWaveLoop) != 0;
        if (silent && replaced) std::printf("MODS_SOUND key=%08X wave=%08X alias=%d rate=%u gain=%.4f pitch=%.4f near=%.2f far=%.2f\n",
            hash,voice.wave,alias!=nullptr,voice.sample->rate,static_cast<double>(voice.source_volume),
            static_cast<double>(voice.source_pitch),static_cast<double>(voice.range.near_distance),static_cast<double>(voice.range.far_distance));
        if (silent && alias && actor)
            std::printf("AUDIO_ALIAS request=%08X wave=%08X gain=%.2f pitch=%.2f actor=%08X bank=%08X\n",
                        hash,alias->wave,static_cast<double>(alias->volume),static_cast<double>(alias->pitch),
                        actor,bank_actors[entry->bank]);
        if (silent && recorder.file.is_open()) std::printf("AUDIO_ASK request=%08X wave=%08X\n",hash,entry->metadata.hash);
        return voice;
    }

    Voice* held(std::uint64_t key) {
        for (auto& voice : voices) if (key && voice.owner == key && !voice.done) return &voice;
        return nullptr;
    }
};

GameAudio::GameAudio() : state_(std::make_unique<State>()) {}
GameAudio::~GameAudio() = default;
void GameAudio::record(const std::filesystem::path& path) { state_->recorder.open(path); }

bool GameAudio::start(const std::filesystem::path& root, bool silent) {
    state_->index(root);
    state_->trace_audio_index(silent); // WBK and GLOBAL positive controls
    return !state_->entries.empty() && state_->open(silent);
}

bool GameAudio::play(std::string_view name, float volume, float pan, float pitch, AudioLayer layer, bool loop, std::uint32_t actor) {
    return play(openusm::retail_hash(name),volume,pan,pitch,layer,loop,actor);
}

bool GameAudio::play(std::uint32_t hash, float volume, float pan, float pitch, AudioLayer layer, bool loop, std::uint32_t actor) {
    if (!ready()) return false;
    if (loop && layer != AudioLayer::Effect) {
        const Lock hold(state_->mutex);
        for (auto& voice : state_->voices) {
            if (voice.layer != layer || voice.owner || voice.done || static_cast<std::uint32_t>(voice.key) != hash) continue;
            voice.volume = volume;
            voice.pan = pan;
            voice.pitch = pitch;
            return true;
        }
    }
    auto voice = layer==AudioLayer::Music ? state_->music_voice(hash,actor) : state_->prepare(hash,actor); // MODS: replacement
    if (!voice) return false;
    voice->volume = volume;
    voice->pan = pan;
    voice->pitch = pitch;
    voice->layer = layer;
    // Tracks loop when their wave says so; the caller decides the rest.
    voice->loop = loop || (layer == AudioLayer::Music && voice->loop);
    const Lock hold(state_->mutex);
    auto& voices = state_->voices;
    if (layer != AudioLayer::Effect) voices.erase(std::remove_if(voices.begin(),voices.end(),[&](const auto& other) {
        return other.layer == layer && !other.owner; }),voices.end());
    voices.push_back(std::move(*voice));
    return true;
}

bool GameAudio::fetch(std::uint32_t hash) {
    if (!ready()) return true;
    const auto* entry = state_->select(hash,0);
    if (const auto* alias = state_->aliases.lookup(hash,entry != nullptr)) entry = state_->select(alias->wave,0);
    return !entry || state_->fetch(*entry);
}

void GameAudio::preload(std::uint32_t hash, AudioLayer layer, bool arrival) { // [linux-port] upstream preload slots (see game_audio_win32.cpp)
    const bool cue = layer == AudioLayer::Effect || layer == AudioLayer::Voice;
    if (!hash || !ready() || (!cue && layer != AudioLayer::Ambience && layer != AudioLayer::Scene)) return;
    try {
        if (openusm::mods::snapshot()->sounds.count(hash)) return;
        const auto* entry = state_->select(hash,0);
        if (const auto* alias = state_->aliases.lookup(hash,entry != nullptr)) entry = state_->select(alias->wave,0);
        if (!entry || !entry->metadata.bytes || entry->metadata.bytes > 4u*1024u*1024u) return;
        const auto key = State::wave_key(*entry);
        if (state_->cache.count(key) || state_->fetches.count(key)) return;
        auto* target = layer == AudioLayer::Scene ? &state_->scene : arrival ? &state_->arrival_bed : &state_->bed;
        if (cue) {
            if (entry->metadata.bytes > 256u*1024u) return;
            std::size_t bytes = entry->metadata.bytes;
            target = nullptr;
            for (auto& candidate : state_->cues) {
                if (candidate.key == key && candidate.job) {
                    candidate.retired = false;
                    return;
                }
                if (candidate.job) bytes += candidate.job->entry.metadata.bytes;
                else if (!target) target = &candidate;
            }
            if (!target || bytes > 10u*256u*1024u) return;
        }
        auto& slot = *target;
        if (slot.key == key && (slot.job || slot.retained)) {
            slot.retired = false;
            return;
        }
        if (slot.job && !slot.job->finished.load(std::memory_order_acquire)) return;
        auto job = std::make_unique<State::Fetch>(state_->banks[entry->bank],*entry);
        job->work = CreateThreadpoolWork(&State::Fetch::callback,job.get(),nullptr);
        if (!job->work) return;
        slot.retained.reset();
        slot.key = key;
        slot.retired = false;
        slot.job = std::move(job);
        SubmitThreadpoolWork(slot.job->work);
        std::printf("AUDIO_PRELOAD wave=%08X bytes=%u\n",entry->metadata.hash,entry->metadata.bytes);
    } catch (...) {}
}

void GameAudio::release_preloads() noexcept { // [linux-port] upstream semantics
    for (auto* slot : state_->preloads()) {
        slot->retained.reset();
        slot->retired = slot->job != nullptr;
    }
}

std::vector<std::uint32_t> GameAudio::dialogue_hashes() const { // [linux-port] upstream semantics
    std::vector<std::uint32_t> scripted, ambient;
    const Lock hold(state_->mutex);
    if (state_->paused) return {};
    for (auto it = state_->voices.rbegin(); it != state_->voices.rend(); ++it) {
        if (it->done || !it->sounding || !it->sample || (!it->speaker && it->layer != AudioLayer::Voice)) continue;
        auto& list = it->speaker >= 0x10000 || it->layer == AudioLayer::Voice ? scripted : ambient;
        list.push_back(static_cast<std::uint32_t>(it->key));
        if (it->wave != list.back()) list.push_back(it->wave);
    }
    scripted.insert(scripted.end(),ambient.begin(),ambient.end());
    return scripted;
}

bool GameAudio::play_at(std::uint32_t hash, const Point& at, float volume, float pitch, std::uint32_t actor) {
    if (!ready()) return false;
    auto voice = state_->prepare(hash,actor,true,State::Read::City);
    if (!voice) return false;
    voice->volume = volume;
    voice->pitch = pitch;
    voice->position = at;
    voice->placed = true;
    voice->loop = false;
    state_->submit_city(std::move(*voice));
    return true;
}

bool GameAudio::hold(std::uint64_t key, std::uint32_t hash, const Point* at, float volume, float pitch, AudioLayer layer) {
    if (!ready() || !key) return false;
    {
        const Lock hold(state_->mutex);
        const auto* same = state_->held(key);
        if (same && static_cast<std::uint32_t>(same->key) != hash) same = nullptr;
        if (!same) for (auto& voice : state_->voices) if (voice.owner == key) voice.done = true, voice.owner = 0;
    }
    if (adjust(key,at,volume,pitch)) return true;
    auto voice = state_->prepare(hash,0);
    if (!voice) return false;
    voice->owner = key;
    voice->volume = volume;
    voice->pitch = pitch;
    voice->layer = layer;
    voice->placed = at != nullptr;
    if (at) voice->position = *at;
    const Lock hold(state_->mutex);
    state_->voices.push_back(std::move(*voice));
    return true;
}

bool GameAudio::adjust(std::uint64_t key, const Point* at, float volume, float pitch) {
    const Lock hold(state_->mutex);
    auto* voice = state_->held(key);
    if (!voice) return false;
    voice->volume = volume;
    voice->pitch = pitch;
    voice->placed = at != nullptr;
    if (at) voice->position = *at;
    return true;
}

void GameAudio::release(std::uint64_t key) {
    const Lock hold(state_->mutex);
    auto& voices = state_->voices;
    voices.erase(std::remove_if(voices.begin(),voices.end(),[&](const auto& voice) {
        return key && voice.owner == key; }),voices.end());
}

void GameAudio::fade(std::uint64_t key, float seconds) {
    if (!(seconds > 0)) return release(key);
    const Lock hold(state_->mutex);
    if (auto* voice = state_->held(key)) {
        voice->fade_target = 0;
        voice->fade_rate = -voice->fade/seconds;
    }
}

float GameAudio::length(std::uint32_t hash) {
    if (!ready()) return 0;
    const auto voice = state_->prepare(hash,0,true,State::Read::Duration);
    return voice ? voice->seconds() : 0;
}

float GameAudio::say(std::uint32_t speaker, std::uint32_t hash, const Point* at) {
    hush(speaker);
    if (!ready()) return 0;
    // Scripted speakers use 0x10000 + entity handle. Their wait instructions
    // start timing immediately, so only ambient speakers can arrive late.
    const auto mode = speaker >= 0x10000u ? State::Read::Immediate : State::Read::City;
    auto voice = state_->prepare(hash,0,true,mode);
    if (!voice) return 0;
    voice->speaker = speaker;
    voice->placed = at != nullptr;
    if (at) voice->position = *at;
    voice->loop = false;
    const float seconds = voice->seconds();
    state_->submit_city(std::move(*voice));
    return seconds;
}

void GameAudio::pump_city(bool background) {
    for (auto* slot : state_->preloads()) {
        if (slot->retired && slot->job && slot->job->finished.load(std::memory_order_acquire)) {
            slot->job.reset();
            slot->retired = false;
        }
    }
    if (!background && state_->stream_city) state_->cancel_city();
    state_->stream_city = background;
    state_->pump_city();
}

void GameAudio::listen(const mixing::Listener& listener) {
    const Lock hold(state_->mutex);
    state_->listener = listener;
}

void GameAudio::hush(std::uint32_t speaker) {
    if (!speaker) return;
    state_->cancel_city(speaker);
    const Lock hold(state_->mutex);
    auto& voices = state_->voices;
    voices.erase(std::remove_if(voices.begin(),voices.end(),[&](const auto& voice) { return voice.speaker == speaker; }),voices.end());
}

void GameAudio::stop(AudioLayer layer) {
    if (layer == AudioLayer::Effect) state_->cancel_city();
    const Lock hold(state_->mutex);
    auto& voices = state_->voices;
    voices.erase(std::remove_if(voices.begin(),voices.end(),[&](const auto& voice) { return voice.layer == layer; }),voices.end());
}
void GameAudio::fade(AudioLayer layer, float seconds, float target) {
    const Lock hold(state_->mutex);
    for (auto& voice : state_->voices) {
        if (voice.layer != layer) continue;
        voice.fade_target = std::clamp(target,0.0f,1.0f);
        if (!(seconds > 0)) {
            voice.fade = voice.fade_target;
            voice.fade_rate = 0;
            voice.done = voice.fade_target <= 0;
        } else {
            voice.fade_rate = (voice.fade_target-voice.fade)/seconds;
        }
    }
}
void GameAudio::fade_in(AudioLayer layer, float seconds) {
    {
        const Lock hold(state_->mutex);
        for (auto& voice : state_->voices)
            if (voice.layer == layer) voice.fade = 0;
    }
    fade(layer,seconds,1);
}
bool GameAudio::play_playlist(std::shared_ptr<const WavePcm> pcm) { // [linux-port] upstream Playlist voice (see game_audio_win32.cpp)
    if (!ready() || !pcm || !pcm->rate || !pcm->channels || pcm->samples.empty()) return false;
    Voice v;
    v.layer=AudioLayer::Playlist;
    v.fade=0;
    v.fade_rate=1.0f/0.30f;
    v.group=mixing::Group::Music;
    v.pool=mixing::Pool::StreamedMusic;
    v.priority=true;
    v.sample=std::move(pcm);
    v.retries=mixing::kRetryFrames;
    stop(AudioLayer::Playlist);
    const Lock hold(state_->mutex);
    state_->voices.push_back(std::move(v));
    return true;
}
#include "mods_music_refresh.inl" // MODS: keep the music clock
void GameAudio::clear(bool keep_music) {
    state_->cancel_city();
    const Lock hold(state_->mutex);
    auto& voices = state_->voices;
    const auto previous=voices.size(); // count below the lock
    state_->trace_audio_loops(); // metadata before clearing
    voices.erase(std::remove_if(voices.begin(),voices.end(),[&](const auto& voice) {
        return !keep_music || voice.layer != AudioLayer::Music; }),voices.end());
    state_->trace_audio_reset(keep_music,previous); // identify surviving layers
    state_->master = 1;
}
void GameAudio::pause(bool paused) { const Lock hold(state_->mutex); state_->paused = paused; }
void GameAudio::set_gains(float sound, float music) {
    const Lock hold(state_->mutex);
    state_->sound_gain = std::clamp(sound,0.0f,1.0f);
    state_->music_gain = std::clamp(music,0.0f,1.0f);
}
void GameAudio::set_master(float gain) {
    const Lock hold(state_->mutex);
    state_->master = std::clamp(gain,0.0f,1.0f);
}
float GameAudio::duration(AudioLayer layer) const {
    const Lock hold(state_->mutex);
    for (const auto& voice : state_->voices)
        if (voice.layer == layer && !voice.done)
            return static_cast<float>(voice.sample->samples.size()/voice.sample->channels)/static_cast<float>(voice.sample->rate);
    return 0;
}
bool GameAudio::playing(AudioLayer layer) const { return duration(layer) > 0; }
bool GameAudio::ready() const { return state_->thread != nullptr; }
std::size_t GameAudio::decoded() const { return state_->clips_decoded; }
std::uint32_t GameAudio::submitted_audible() const { return state_->audible; }
