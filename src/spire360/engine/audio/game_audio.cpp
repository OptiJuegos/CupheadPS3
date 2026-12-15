#include "game_audio.h"
#include <ctype.h>
#include "../core/cue_ledger.h"
#include "../core/pack.h"
#include "decoder.h"
#include <algorithm>

namespace spire {
namespace {
bool is_audio_call(const std::string& call) {
    return call.compare(0, 14, "NAudioManager.") == 0 || call.find("NRunMusicController.") == 0 ||
        call.compare(0, 19, "NDebugAudioManager.") == 0 || call == "NCreature.StartSfxLoop" || call == "NCreature.StopSfxLoop";
}
}
GameAudio::GameAudio(const Pack* pack) : pack_(pack), events_(pack), music_id_(0), ambience_id_(0), rng_(0x39ba1u),
    floor_(-1), context_progress_(-1), expected_progress_(-1), held_floor_(-2), game_over_(false), clock_(0), remainder_(0), recording_(NULL), recorded_frames_(0), waiting_(0),
    stopping_(false), mix_worst_(0), mix_total_(0), slow_logged_(-1e9), mix_count_(0), dry_(false) {
    /* The banks every screen uses, parsed before the first sound (sfx.bank
     * alone is a long parse, a hitch at the first attack otherwise). */
    if (events_.available()) {
        events_.preload("Master.bank");
        events_.preload("sfx.bank");
        events_.preload("ambience.bank");
    }
}
namespace {
void le_word(FILE* file, u32 value, int count) { for (int i = 0; i < count; ++i) fputc((int)((value >> (i * 8)) & 255), file); }
void wave_header(FILE* file, u32 frames) {
    rewind(file); fwrite("RIFF", 1, 4, file); le_word(file, frames * 4 + 36, 4); fwrite("WAVEfmt ", 1, 8, file);
    le_word(file, 16, 4); le_word(file, 1, 2); le_word(file, 2, 2); le_word(file, 48000, 4); le_word(file, 192000, 4);
    le_word(file, 4, 2); le_word(file, 16, 2); fwrite("data", 1, 4, file); le_word(file, frames * 4, 4);
}
}
/* lock_ on the game's thread: counted while it waits, so the mix, which
 * held it for every chunk the output wanted (on the console, seconds at a
 * time while many voices read from the USB drive: the frame loop stood
 * still in a cue), lets it in after the chunk it is rendering. */
class GameLock {
public:
    explicit GameLock(GameAudio* a) : a_(a) {
        ++a_->waiting_;
        a_->lock_.lock();
        --a_->waiting_;
    }
    ~GameLock() { a_->lock_.unlock(); }

private:
    GameLock(const GameLock&);
    GameLock& operator=(const GameLock&);
    GameAudio* a_;
};

GameAudio::~GameAudio() {
    stopping_ = true;
    thread_.join();
    AudioDecoder::stop_loader();
    if (recording_) { wave_header(recording_, recorded_frames_); fclose(recording_); }
}
/* The sounds kept with the loader: the act's music (four stems, 10-12 MB)
 * and ambience beside the effects. */
enum { KEPT_BUDGET = 32 * 1024 * 1024 };

bool GameAudio::start_thread(int hw_thread, int loader_hw_thread) {
    if (!output_.active() || thread_.started()) return false;
    /* 12 buffers, 64 ms (the XAudio2 path's; the xSDK feeder's were set as
     * it opened) */
    output_.set_queue(12);
    /* No reads in the mix or under its lock: a stream's refill waited for
     * the drive, behind a texture's piece (Pack::read_span), and a sound's
     * first play read it whole in a cue, the mix waiting for the lock: the
     * music's dropouts and crackles in slow moments (rp103) */
    AudioDecoder::start_loader(pack_, loader_hw_thread, KEPT_BUDGET);
    return thread_.start(thread_main, this, hw_thread);
}
void GameAudio::mix_times(double* worst_ms, double* average_ms, int* count) {
    /* as the game's thread: a plain lock waited while the mix, behind,
     * never let go (the frame loop stood at every 600th frame, rp105) */
    GameLock lock(this);
    *worst_ms = mix_worst_;
    *average_ms = mix_count_ ? mix_total_ / mix_count_ : 0;
    *count = mix_count_;
    mix_worst_ = mix_total_ = 0;
    mix_count_ = 0;
}
/* the chunks (5.3 ms each) the mix renders before it lets the lock go
 * and sleeps */
enum { MIX_RUN = 4 };
void GameAudio::thread_main(void* self) {
    GameAudio* a = (GameAudio*)self;
    float samples[512];
    while (!a->stopping_) {
        g_trace_audio = "locking";
        /* At most MIX_RUN chunks a turn, then a sleep: a mix behind the
         * output (more than 5.3 ms a chunk) ran on without one, at the
         * feeder's priority, and the loader under it on its hardware thread
         * never ran again; the sounds it was decoding stayed silent, the
         * crackle never ended (rp105). */
        int run = 0;
        {
            ScopedLock lock(a->lock_);
            g_trace_audio = "mixing";
            while (run < MIX_RUN && a->output_.demand()) {
                ++run;
                double t0 = clock_ms();
                a->render(samples, 256);
                double t = clock_ms() - t0;
                if (t > a->mix_worst_) a->mix_worst_ = t;
                /* longer than the output holds: what was playing */
                if (t > 40 && t0 - a->slow_logged_ > 1000) {
                    a->slow_logged_ = t0;
                    log_warn("audio: a mix of 5.3 ms took %.0f ms (%u voices: %s)", t, (unsigned)a->events_.active_voices(),
                             a->events_.describe_voices().c_str());
                }
                a->mix_total_ += t;
                ++a->mix_count_;
                if (!a->output_.submit(samples, 256)) break;
                /* the game's thread waits for the lock: its turn, the rest after the sleep */
                if (a->waiting_) break;
            }
        }
        g_trace_audio = "sleeping";
        sleep_ms(run >= MIX_RUN ? 1 : 2);
    }
}
bool GameAudio::record(const char* path) {
    GameLock lock(this);
    if (recording_) { wave_header(recording_, recorded_frames_); fclose(recording_); }
    recording_ = fopen(path, "wb"); recorded_frames_ = 0;
    if (recording_) wave_header(recording_, 0);
    return recording_ != NULL;
}
bool GameAudio::open_output(bool muted) {
    /* the xSDK feeder's frames ahead, 12 (64 ms) where its default is 8 */
    output_.set_queue(12);
    return output_.open(48000, muted);
}

std::string GameAudio::stream(const std::string& path) {
    if (path.compare(0, 6, "event:") == 0 || path.compare(0, 6, "res://") == 0 || path.find('/') != std::string::npos) return path;
    return "debug_audio/" + path;
}
void GameAudio::ui(const std::string& path, float volume) { GameLock lock(this); events_.play(stream(path), volume); }
/* Their attacks' first plays waited for the loader behind the fight's
 * music (the Decimillipede's second and third segments hit in silence,
 * 462 ms late, rp106); read in the background, behind any sound a voice
 * waits on. */
void GameAudio::warm_monsters(const std::vector<std::string>& ids, const std::vector<std::string>& sfx) {
    std::vector<std::string> names;
    for (size_t i = 0; i < ids.size(); ++i) {
        std::string id = ids[i];
        size_t dot = id.find('.');
        if (dot != std::string::npos) id = id.substr(dot + 1);
        for (size_t k = 0; k < id.size(); ++k) id[k] = (char)tolower((unsigned char)id[k]);
        names.push_back(id);
    }
    events_.warm_monsters(names, sfx);
}

void GameAudio::prefetch(const std::string& path) {
    if (pack_) AudioDecoder::prefetch(*pack_, stream(path));
}
/* Each change of track in the log (a console session's music, for reports
 * of a room's wrong or missing track; a track started again is one that
 * stopped by itself). */
void GameAudio::music(const std::string& path) {
    /* The same track goes on, even once it has ended (NRunMusicController
     * plays a track as it changes: a boss's ends after its victory, and was
     * started over as the rewards' first was taken, rp104); one that did not
     * start is tried again. */
    if (track_ == path && (music_id_ || path.empty())) return;
    log_diag("music: %s%s", path.empty() ? "(none)" : path.c_str(), track_ == path && !path.empty() ? " (again)" : "");
    events_.stop(music_id_, 0.4); track_ = path; music_id_ = path.empty() ? 0 : events_.play(path);
    events_.set_logged(music_id_);
}
void GameAudio::ambience(const std::string& path) {
    /* as music(): the same ambience is not started over once it ended */
    if (ambience_ == path && (ambience_id_ || path.empty())) return;
    log_diag("ambience: %s%s", path.empty() ? "(none)" : path.c_str(),
             ambience_ == path && !path.empty() ? " (again)" : "");
    events_.stop(ambience_id_, 0.5); ambience_ = path; ambience_id_ = path.empty() ? 0 : events_.play(path);
}
void GameAudio::menu() {
    GameLock lock(this);
    stop_room_loops(); pending_.clear(); floor_ = -1; held_floor_ = -2; context_progress_ = -1; expected_progress_ = -1; act_track_.clear();
    ambience(""); events_.global_parameter("Progress", 0);
    music("event:/music/menu_update");
}
void GameAudio::merchant_map(bool open) {
    GameLock lock(this);
    context_progress_ = open ? 9 : 2;
    events_.global_parameter("Progress", (float)context_progress_);
}
void GameAudio::stop_room_loops(const std::string& owner) {
    GameLock lock(this);
    for (std::map<std::string, Loop>::iterator i = loops_.begin(); i != loops_.end();) {
        if (owner.empty() || i->second.owner == owner) { events_.stop(i->second.id, 0.1); loops_.erase(i++); }
        else ++i;
    }
}
void GameAudio::cue(const Json& cue) {
    GameLock lock(this);
    const std::string& kind = cue["t"].str();
    if (kind == "death" || kind == "despawn") { stop_room_loops(cue["who"].str()); return; }
    if (kind == "ui" || kind == "sfx") CueLedger::used(cue);
    std::string path = cue["path"].str(), operation = cue["op"].str(), owner = cue["who"].str();
    float volume = cue["volume"].f(1);
    float variance = 0;
    std::string loop_parameter = cue.has("loop_param") ? cue["loop_param"].str() : "loop";
    float loop_stop = cue["stop_value"].f(1);
    Json params = cue["params"];
    if (kind == "ui") {
        const std::string& call = cue["call"].str();
        if (!is_audio_call(call)) { CueLedger::retract(cue); return; }
        const Json& a = cue["args"];
        std::string method = call.substr(call.find('.') + 1);
        path = a[(size_t)0].str();
        if (method == "PlayOneShot" || method == "Play") {
            operation = "play";
            if (a[1].is_object()) { params = a[1]; volume = a[2].f(1); }
            else volume = a[1].f(1);
            if (call == "NDebugAudioManager.Play") {
                const std::string& v = a[2].str();
                variance = v == "Small" ? 0.02f : v == "Medium" ? 0.05f : v == "Large" ? 0.1f : v == "TooMuch" ? 0.2f : 0;
            }
        } else if (method == "PlayLoop" || method == "StartSfxLoop") {
            operation = "loop";
            if (a[1].is_bool() && !a[1].b()) loop_parameter.clear();
            if (a[1].is_string()) { loop_parameter = a[1].str(); loop_stop = a[2].f(1); }
        }
        else if (method == "StopLoop" || method == "StopSfxLoop") operation = "stop";
        else if (method == "SetParam") { operation = "param"; params.set(a[1].str(), a[2]); }
        else if (method == "StopAllLoops" || method == "StopAll") { stop_room_loops(); return; }
        else if (call == "NDebugAudioManager.Stop") {
            /* Stop(handle, fadeTime = 0.5): the voice that Play gave it,
             * faded out */
            std::map<int, u32>::iterator v = debug_voices_.find(a[(size_t)0].i(-1));
            if (v == debug_voices_.end()) { CueLedger::retract(cue); return; }
            events_.stop(v->second, a.size() > 1 ? a[1].f(0.5f) : 0.5f);
            debug_voices_.erase(v);
            return;
        }
        else if (method == "PlayMusic" || method == "PlayCustomMusic") { music(path); return; }
        else if (method == "StopCustomMusic") { music(act_track_); events_.global_parameter("Progress", 7); return; }
        else if (method == "StopMusic") { music(""); return; }
        else if (method == "UpdateMusicParameter" || method == "UpdateCustomTrack") {
            if (a[1].is_string()) events_.parameter_label(music_id_, path, a[1].str());
            else events_.parameter(music_id_, path, a[1].f());
            return;
        } else if (method == "TriggerEliteSecondPhase") { events_.global_parameter("Progress", 8); return; }
        else if (method == "UpdateTrack") {
            /* GetTrack(CombatEnd) at the fight's end: its music turns as
             * the blow lands; held for the rewards screen it came the
             * death's animation and a second late (ShowRewards' wait),
             * then the transition's own bars (rp111) */
            if (expected_progress_ >= 0 && expected_progress_ != context_progress_) {
                log_diag("music progress: %d (the combat's end)", expected_progress_);
                events_.global_parameter("Progress", (float)expected_progress_);
                context_progress_ = expected_progress_;
            }
            expected_progress_ = -1;
            return;
        }
        else if (method == "TriggerCampfireGoingOut") { events_.parameter(ambience_id_, "Campfire", 1); return; }
        else { CueLedger::retract(cue); return; }
    } else if (kind != "sfx") return;
    if (path.empty()) return;
    std::string loop_key = owner + ":" + path;
    if (operation == "param") {
        for (std::map<std::string, Loop>::iterator i = loops_.begin(); i != loops_.end(); ++i)
            if (i->first == loop_key || (owner.empty() && i->first.substr(i->first.find(':') + 1) == path))
                for (size_t k = 0; k < params.keys().size(); ++k) events_.parameter(i->second.id, params.keys()[k], params.get(params.keys()[k]).f());
    } else if (operation == "stop") {
        if (!loops_.count(loop_key)) return;
        Loop loop = loops_[loop_key]; loops_.erase(loop_key);
        if (loop.parameter.empty()) events_.stop(loop.id, 0.1);
        else events_.parameter(loop.id, loop.parameter, loop.stop_value);
    } else if (operation == "loop") {
        if (loops_.count(loop_key) && events_.playing(loops_[loop_key].id)) return;
        Loop loop; loop.id = events_.play(stream(path), volume, params); loop.owner = owner;
        loop.parameter = loop_parameter;
        loop.stop_value = loop_stop; loops_[loop_key] = loop;
    } else {
        std::string name = stream(path);
        if (name.size() >= 5 && name.substr(name.size() - 5) == ".tres") {
            std::vector<u8> bytes;
            if (pack_->read(name.c_str(), bytes)) {
                std::string error;
                Json doc = Json::parse((const char*)&bytes[0], bytes.size(), &error);
                if (doc["type"].str() == "AudioStreamRandomizer") {
                    int count = doc["resource"]["streams_count"].i();
                    rng_ = rng_ * 1664525u + 1013904223u;
                    if (count > 0) name = doc["resource"].get(format("stream_%u/stream", (rng_ >> 8) % (unsigned)count))["ext"].str();
                }
            }
        }
        u32 id = events_.play(name, volume, params);
        if (variance > 0) { rng_ = rng_ * 1664525u + 1013904223u; events_.pitch(id, 1 + (((rng_ >> 8) / 16777216.0f) * 2 - 1) * variance); }
        if (cue["handle"].is_number()) {
            if (debug_voices_.size() > 64) debug_voices_.clear();
            debug_voices_[cue["handle"].i()] = id;
        }
    }
}
void GameAudio::steps(const Json& steps) {
    GameLock lock(this);
    double delay = 0;
    for (size_t i = 0; i < steps.size(); ++i) for (size_t k = 0; k < steps[i].size(); ++k) {
        const Json& c = steps[i][k];
        if (c["t"].str() == "wait") delay += c["ms"].num() / 1000;
        else if (c["t"].str() == "sfx" || is_audio_call(c["call"].str())) {
            /* "delay": a sound of a task the game runs alongside */
            Scheduled scheduled; scheduled.at = clock_ + delay + c["delay"].num(0) / 1000; scheduled.cue = c; pending_.push_back(scheduled);
        }
    }
}
void GameAudio::game_over() {
    stop_room_loops();
    GameLock lock(this);
    if (game_over_) return;
    game_over_ = true;
    music("");
    ambience("");
    ui("event:/temp/sfx/game_over");
}

void GameAudio::prepare(const Json& d) {
    const Json& a = d["context"]["audio"];
    if (a.is_null()) return;
    std::string bank = a["bank"].str();
    size_t slash = bank.find_last_of('/'); if (slash != std::string::npos) bank = bank.substr(slash + 1);
    /* The act's bank and the banks of the tracks about to play, parsed
     * before the lock: the audio thread keeps mixing (a parse under it
     * was a gap in the music). */
    events_.prefer_bank(bank);
    events_.preload(bank);
    events_.preload_for(a["custom"].str().empty() ? a["track"].str() : a["custom"].str());
    events_.preload_for(a["ambience"].str());
    pin_music(a);
}

/* An act's music is a few long stems (3 MB each, minutes long) under every
 * room of it; in the sounds' budget the effects pushed them out, and each
 * fight, event or victory read them again from the USB drive, starting up
 * to 0.7 s late, the sounds asked for meanwhile waiting behind them (rp112).
 * The act's track (or a fight's own: a boss), its ambience and the boss's
 * ahead stay kept, read in the background from the run's first screen. */
void GameAudio::pin_music(const Json& a) {
    const std::string& track = a["track"].str();
    const std::string& custom = a["custom"].str();
    if (track != pinned_act_) {
        pinned_act_ = track;
        boss_music_.clear();
    }
    std::string key = (custom.empty() ? track : custom) + "|" + a["ambience"].str() + "|" + (custom.empty() ? boss_music_ : "");
    if (key == pinned_key_ || !pack_) return;
    pinned_key_ = key;
    std::vector<std::string> samples;
    events_.samples_of(custom.empty() ? track : custom, samples);
    events_.samples_of(a["ambience"].str(), samples);
    if (custom.empty() && !boss_music_.empty()) {
        events_.preload_for(boss_music_);
        events_.samples_of(boss_music_, samples);
    }
    AudioDecoder::set_pinned(*pack_, samples);
    log_diag("music kept: %u files (%s)", (unsigned)samples.size(), key.c_str());
}

/* The run's end (its game over, Save and Quit): its music kept no longer,
 * the effects kept let go but for a few MB, the act's parsed banks dropped
 * (a whole run's sounds held 53 MB as it ended, and the menus' pages had
 * no room: the character select made them again as it was used, rp113).
 * A sound a voice plays stays. */
void GameAudio::release_run() {
    {
        GameLock lock(this);
        pinned_key_.clear();
        boss_music_.clear();
        pinned_act_.clear();
    }
    if (pack_) AudioDecoder::set_pinned(*pack_, std::vector<std::string>());
    if (pack_) AudioDecoder::set_held(*pack_, std::vector<std::string>());
    AudioDecoder::let_go(RELEASED_KEEP);
    events_.release_banks();
}

void GameAudio::stop_music() {
    GameLock lock(this);
    music("");
}

bool GameAudio::music_reading() const { return AudioDecoder::pinned_pending() > 0; }

void GameAudio::boss_ahead(const std::string& music) {
    if (music.empty() || music == boss_music_) return;
    boss_music_ = music;
    /* the key changes with it: the next decision's prepare pins it; the
     * map's own (this one) at once */
    Json a;
    a.set("track", Json::make_string(pinned_act_));
    a.set("ambience", Json::make_string(ambience_));
    pin_music(a);
}

void GameAudio::expect(const Json& d) {
    GameLock lock(this);
    const Json& a = d["context"]["audio"];
    expected_progress_ = a.is_null() ? -1 : a["progress"].i(-1);
}

void GameAudio::hold(const Json& d) {
    GameLock lock(this);
    if (d["context"]["audio"].is_null()) return;
    int floor = d["context"]["total_floor"].i();
    if (floor == floor_ || floor == held_floor_) return;
    for (std::map<std::string, Loop>::iterator i = loops_.begin(); i != loops_.end(); ++i) i->second.left = true;
    held_floor_ = floor;
}

void GameAudio::decision(const Json& d) {
    {
        GameLock lock(this);
        expected_progress_ = -1;
    }
    /* the run's end: at once if the death before it did not play it (the
     * act's track must not start again) */
    if (d["decision"].str() == "game_over") {
        game_over();
        return;
    }
    game_over_ = false;
    const Json& a = d["context"]["audio"];
    if (a.is_null()) return;
    prepare(d);
    GameLock lock(this);
    int floor = d["context"]["total_floor"].i();
    if (floor_ != floor) {
        /* the floor left: its loops stop (held: only those playing before
         * the new room was built, not the ones it started) */
        if (held_floor_ == floor) {
            for (std::map<std::string, Loop>::iterator i = loops_.begin(); i != loops_.end();) {
                if (i->second.left) { events_.stop(i->second.id, 0.1); loops_.erase(i++); }
                else ++i;
            }
        } else stop_room_loops();
        floor_ = floor;
    }
    held_floor_ = -2;
    act_track_ = a["track"].str();
    music(a["custom"].str().empty() ? act_track_ : a["custom"].str());
    ambience(a["ambience"].str());
    /* UpdateTrack runs at room/combat changes, not at every card decision.
     * Keep TriggerEliteSecondPhase's Progress=8 until the combat ends. */
    int progress = a["progress"].i();
    if (progress != context_progress_) {
        log_diag("music progress: %d (%s)", progress, d["context"]["room_type"].str().c_str());
        events_.global_parameter("Progress", (float)progress);
        context_progress_ = progress;
    }
    if (d["context"]["room_type"].str() == "RestSite") events_.parameter(ambience_id_, "Campfire", d["done"].b() ? 1.0f : 0.0f);
}
void GameAudio::render(float* out, int count) {
    int cursor = 0;
    while (cursor < count) {
        int part = count - cursor;
        for (size_t i = 0; i < pending_.size();) {
            if (pending_[i].at <= clock_ + 0.0000001) { cue(pending_[i].cue); pending_.erase(pending_.begin() + i); }
            else { int until = (int)ceil((pending_[i].at - clock_) * 48000 - 0.0001); if (until > 0 && until < part) part = until; ++i; }
        }
        if (dry_) {
            events_.stop_all(0);
            for (int k = 0; k < part * 2; ++k) out[cursor * 2 + k] = 0;
        } else {
            events_.render(out + cursor * 2, part);
        }
        if (recording_ && recorded_frames_ < 0x3fffffffU - (u32)part) {
            for (int k = 0; k < part * 2; ++k) {
                int sample = (int)(clampf(out[cursor * 2 + k], -1, 1) * 32767);
                le_word(recording_, (u32)sample, 2);
            }
            recorded_frames_ += part;
        }
        clock_ += part / 48000.0; cursor += part;
    }
}
void GameAudio::update(double dt) {
    /* the music's changes the mix made (its thread writes no log) */
    std::vector<std::string> notes;
    events_.take_notes(notes);
    for (size_t i = 0; i < notes.size(); ++i) log_diag("%s", notes[i].c_str());
    if (thread_.started()) return;
    GameLock lock(this);
    float samples[512];
    if (output_.active()) {
        while (output_.demand()) { render(samples, 256); if (!output_.submit(samples, 256)) break; }
    } else {
        remainder_ += dt * 48000;
        int frames = (int)remainder_; remainder_ -= frames;
        while (frames > 0) { int part = frames < 256 ? frames : 256; render(samples, part); frames -= part; }
    }
}
}
