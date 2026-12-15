#include "events.h"
#include "decoder.h"
#include "mixer.h"
#include "../core/pack.h"
#include "../core/thread.h"
#include <math.h>
#include <set>
#include <string.h>

namespace spire {
/* --audio-trace: every event started, every timeline jump (a music
 * section's change by its parameters) */
static bool g_trace_plays = false;

namespace {
const double EPS = 0.0000001;
double mind(double a, double b) { return a < b ? a : b; }
double maxd(double a, double b) { return a > b ? a : b; }
float lerpf(float a, float b, float t) { return a + (b - a) * t; }
float db_gain(float db) { return db <= -80 ? 0 : (float)pow(10.0, db / 20.0); }
float pitch_ratio(float semitones) { return (float)pow(2.0, semitones / 12.0); }
std::string resource_path(const std::string& path) { return path.compare(0, 6, "res://") == 0 ? path.substr(6) : path; }
float curve_value(const Json& points, double x, float fallback) {
    if (!points.size()) return fallback;
    if (x <= points[(size_t)0][(size_t)0].num()) return points[(size_t)0][1].f();
    for (size_t i = 1; i < points.size(); ++i) {
        double a = points[i - 1][(size_t)0].num(), b = points[i][(size_t)0].num();
        if (x > b) continue;
        float t = b > a ? (float)((x - a) / (b - a)) : 1;
        if (points[i - 1][3].i() == 3) t = 0; /* discrete/labeled parameter */
        else {
            float shape = points[i - 1][2].f();
            if (shape > 0) t = (float)pow(t, 1 + shape * 4);
            else if (shape < 0) t = 1 - (float)pow(1 - t, 1 - shape * 4);
        }
        return lerpf(points[i - 1][1].f(), points[i][1].f(), t);
    }
    return points[points.size() - 1][1].f();
}
/* Studio's volume fader taper: a volume automation curve's values are fader
 * positions, -42 the bottom (silence), -20 and above decibels as they are
 * (the banks' own property mappings are all this one; 91 of their 138
 * volume curves rest at -42, none lower). Applied as decibels, -42 left
 * every section's muted music stems faintly on (the rest site's music; a
 * fire's crackle on after it went out). */
float fader_db(float position) {
    static const float x[] = { -42, -39, -36, -32, -27, -20 }, y[] = { -80, -60, -50, -40, -30, -20 };
    if (position >= -20) return position;
    if (position <= -42) return -80;
    for (int i = 1; i < 6; ++i)
        if (position <= x[i]) return lerpf(y[i - 1], y[i], (position - x[i - 1]) / (x[i] - x[i - 1]));
    return position;
}
bool read_json(const Pack* pack, const std::string& path, Json& out) {
    std::vector<u8> bytes;
    if (!pack || !pack->read(path.c_str(), bytes) || bytes.empty()) return false;
    std::string error;
    out = Json::parse((const char*)&bytes[0], bytes.size(), &error);
    return error.empty() && out.is_object();
}
}

/* The events' update: every TICK_FRAMES output frames at most (an
 * instrument's start, release or cutoff still splits a chunk where it
 * falls; levels ramp across it). Each 64 frames, the ticks were 60% of the
 * mix on the PC (rp105), more on the console, where the mix fell behind. */
enum { TICK_FRAMES = 256 };
/* how long before a timeline's jump its destination's decoders are set up
 * (the console's loader takes tens of ms a seek, more when it is busy) */
const double PREPARE_AHEAD = 3.0;
struct AudioEvents::Impl {
    struct Bank { std::string name; Json doc; std::map<std::string, Json> streams; int references; Bank() : references(0) {} };
    struct Player;
    struct Child {
        Player* player;
        int box; /* >=0 timeline, -1 event trigger, -2 parameter trigger */
        std::string key;
        Child(Player* p, int b, const std::string& k) : player(p), box(b), key(k) {}
    };
    struct Player {
        Impl* system;
        Bank* bank;
        const Json* def;
        Player* context;
        bool event, started, done, first, releasing;
        u32 voice;
        double age, pos, delay, cutoff, release_at, release_time, next_spawn;
        float volume, pitch, gain_db, pitch_st;
        double bridge_start, fade_in;
        const Json* bridge;
        const Json* fade_curves;
        Player* fade_owner;
        double fade_start, source_timeline;
        bool destination_started;
        bool transition_release;
        int repeats, selected, spawn_count;
        std::string key, category;
        std::vector<Child> children;
        std::map<std::string, float> values;
        std::map<std::string, float> targets;
        std::map<std::string, bool> enabled;
        /* A Random modulator's value, drawn the first time it is read */
        struct Randoms {
            std::vector<float> value;
            std::vector<char> drawn;
        };
        Randoms def_randoms;
        std::map<std::string, bool> transitions;
        /* What every tick reads, taken from the bank's (unchanging) data
         * once: the node's kind and whether it has modulators or controls;
         * an event's boxes and transitions (times, keys); the bus chain (on
         * the first levels(), when the original looked it up). */
        enum Kind { K_OTHER, K_WAVEFORM, K_MULTI, K_EVENT, K_COMMAND, K_SCATTERER, K_SILENCE };
        int kind;
        bool def_props;
        double end_at;
        std::vector<double> box_at, box_end;
        std::vector<char> box_locked;
        std::vector<std::string> box_keys;
        std::vector<double> tr_at, tr_end;
        std::vector<std::string> tr_keys;
        std::vector<char> tr_prepared; /* its destination's decoders set up ahead */
        struct BusStep {
            const Json* bus;
            std::string id;
            float volume, pitch;
            bool props;
            Randoms randoms;
        };
        std::vector<BusStep> chain;
        bool chain_ready;
        bool untriggered; /* its conditions stopped holding (untrigger) */
        bool locked;      /* in a timeline's box (or under one): its long sounds keep to it */
        /* under the event set_logged named (the music): its changes noted */
        bool logged() const {
            const Player* p = this;
            while (p->context) p = p->context;
            return system->logged_root && p == system->logged_root;
        }
        Player(Impl* s, Bank* b, const Json* d, bool e, Player* ctx, const std::string& k)
            : system(s), bank(b), def(d), context(ctx), event(e), started(false), done(false), first(true), releasing(false),
              voice(0), age(0), pos(0), delay(0), cutoff(-1), release_at(0), release_time(0), next_spawn(0), volume(1), pitch(1),
              gain_db(0), pitch_st(0), bridge_start(0), fade_in(0), bridge(NULL), fade_curves(NULL), fade_owner(NULL),
              fade_start(0), source_timeline(-1), destination_started(false), transition_release(false),
              repeats(0), selected(-1), spawn_count(0), key(k), kind(K_OTHER), def_props(false), end_at(0),
              chain_ready(false), untriggered(false), locked(false) {
            ++bank->references;
            if (event) {
                end_at = (*def)["end"].num();
                const Json& boxes = (*def)["boxes"];
                for (size_t i = 0; i < boxes.size(); ++i) {
                    double at = boxes[i]["at"].num();
                    box_at.push_back(at);
                    box_end.push_back(at + boxes[i]["length"].num());
                    box_locked.push_back(boxes[i]["locked"].b() ? 1 : 0);
                    box_keys.push_back("box:" + format("%u", (unsigned)i));
                }
                const Json& trans = (*def)["transitions"];
                for (size_t i = 0; i < trans.size(); ++i) {
                    tr_at.push_back(trans[i]["at"].num());
                    tr_end.push_back(trans[i]["end"].num());
                    tr_keys.push_back(format("%u", (unsigned)i));
                    tr_prepared.push_back(0);
                }
                const Json& params = (*def)["parameters"];
                for (size_t i = 0; i < params.size(); ++i) {
                    const std::string& n = params[i].str();
                    values[n] = ctx ? ctx->parameter(n) : b->doc["parameters"].get(n)["defaultValue"].f();
                    if (ctx) targets[n] = ctx->desired_parameter(n);
                }
            } else {
                repeats = (*def)["loops"].i();
                delay = s->range((*def)["delay"][(size_t)0].f(), (*def)["delay"][1].f());
                gain_db = (*def)["volume"].f(); pitch_st = (*def)["pitch"].f();
                const std::string& k_name = (*def)["kind"].str();
                kind = k_name == "waveform" ? K_WAVEFORM : k_name == "multi" ? K_MULTI : k_name == "event" ? K_EVENT
                     : k_name == "command" ? K_COMMAND : k_name == "scatterer" ? K_SCATTERER : k_name == "silence" ? K_SILENCE
                     : K_OTHER;
                def_props = (*def)["mods"].size() > 0 || (*def)["controls"].size() > 0;
            }
        }
        ~Player() { clear(0); if (voice) system->mixer.stop(voice); --bank->references; }
        void clear(double fade) {
            for (size_t i = 0; i < children.size(); ++i) {
                children[i].player->detach(fade); delete children[i].player;
            }
            children.clear();
        }
        void detach(double fade) {
            if (voice) { system->mixer.stop(voice, fade); voice = 0; }
            for (size_t i = 0; i < children.size(); ++i) children[i].player->detach(fade);
        }
        float parameter(const std::string& name) const {
            std::map<std::string, float>::const_iterator g = system->globals.find(name);
            if (g != system->globals.end()) return g->second;
            std::map<std::string, float>::const_iterator v = values.find(name);
            if (v != values.end()) return v->second;
            return context ? context->parameter(name) : 0;
        }
        float desired_parameter(const std::string& name) const {
            std::map<std::string, float>::const_iterator target = targets.find(name);
            if (target != targets.end()) return target->second;
            return context ? context->desired_parameter(name) : parameter(name);
        }
        void set_parameter(const std::string& name, float value) {
            const Json& p = bank->doc["parameters"].get(name);
            if (!p.is_null()) value = clampf(value, p["minimum"].f(), p["maximum"].f());
            if (event && values.count(name)) {
                if (p["seekSpeed"].f() > 0) targets[name] = value;
                else values[name] = value;
            }
            for (size_t i = 0; i < children.size(); ++i) children[i].player->set_parameter(name, value);
        }
        bool matches(const Json& conditions) const {
            size_t n = conditions.size();
            if (!n) return true;
            /* Repeated ranges of the same parameter are alternatives: each
             * parameter needs one of its ranges */
            for (size_t i = 0; i < n; ++i) {
                const std::string& name = conditions[i][(size_t)0].str();
                bool seen = false;
                for (size_t j = 0; j < i && !seen; ++j) seen = conditions[j][(size_t)0].str() == name;
                if (seen) continue;
                float value = parameter(name);
                /* A discrete parameter's value k is the range k..k+1, its
                 * end excluded: Progress 2 (Merchant) is not 1..2 (Enemy),
                 * and "Unknown or Treasure" is 4..5 with 5..6. The banks'
                 * discrete parameters (flag 8) are their labeled ones. A
                 * continuous one's range includes both ends (1..1). */
                bool discrete = bank->doc["parameters"].get(name)["labels"].size() > 0;
                bool hit = false;
                for (size_t j = i; j < n && !hit; ++j)
                    if (conditions[j][(size_t)0].str() == name)
                        hit = value + EPS >= conditions[j][1].num() &&
                              (discrete ? value + EPS < conditions[j][2].num() : value <= conditions[j][2].num() + EPS);
                if (!hit) return false;
            }
            return true;
        }
        double timeline_position() const {
            if (source_timeline >= 0 && fade_owner) return source_timeline + fade_owner->age - fade_start;
            return event ? pos : context ? context->timeline_position() : age;
        }
        void properties(const Json& d, Randoms& randoms, float& db, float& st) {
            float db_mod = 0, st_mod = 0;
            const Json& mods = d["mods"];
            for (size_t i = 0; i < mods.size(); ++i) {
                const Json& m = mods[i];
                int property = m["property"].i();
                if (property != 0 && property != 1) continue;
                float value = 0;
                if (m["kind"].str() == "Random") {
                    if (randoms.drawn.size() < mods.size()) {
                        randoms.drawn.resize(mods.size(), 0);
                        randoms.value.resize(mods.size(), 0);
                    }
                    if (!randoms.drawn[i]) {
                        /* Studio's normalized pitch randomizer spans 48 semitones. */
                        float amount = m["amount"].f() * (property == 1 ? 0.48f : 0.8f);
                        randoms.value[i] = system->range(-amount, amount);
                        randoms.drawn[i] = 1;
                    }
                    value = randoms.value[i];
                } else if (m["kind"].str() == "ADSR") {
                    double t = age - delay, a = m["attackTime"].num() / 1000,
                           h = m["holdTime"].num() / 1000, dec = m["decayTime"].num() / 1000;
                    if (a > 0 && t < a) value = lerpf(m["initialValue"].f(), m["peakValue"].f(), (float)(t / a));
                    else if (t < a + h) value = m["peakValue"].f();
                    else if (dec > 0 && t < a + h + dec) value = lerpf(m["peakValue"].f(), m["sustainValue"].f(), (float)((t - a - h) / dec));
                    else value = m["sustainValue"].f();
                }
                if (property == 0) db_mod += value; else st_mod += value;
            }
            const Json& controls = d["controls"];
            for (size_t i = 0; i < controls.size(); ++i) {
                const Json& c = controls[i];
                double x = c["parameter"].str().empty() ? timeline_position() : parameter(c["parameter"].str());
                float value = curve_value(c["points"], x, 0);
                if (c["property"].i() == 0) db = fader_db(value); else st = value;
            }
            db += db_mod; st += st_mod;
        }
        void build_chain() {
            chain_ready = true;
            std::string bus = (*def)["bus"].str();
            for (int depth = 0; depth <= 24; ++depth) {
                const Json* b = &bank->doc["buses"].get(bus);
                if (b->is_null() && bank->name != "Master.bank") {
                    Bank* master = system->load("Master.bank");
                    if (master) b = &master->doc["buses"].get(bus);
                }
                if (b->is_null()) return;
                BusStep step;
                step.bus = b;
                step.id = bus;
                step.volume = (*b)["volume"].f();
                step.pitch = (*b)["pitch"].f();
                step.props = (*b)["mods"].size() > 0 || (*b)["controls"].size() > 0;
                chain.push_back(step);
                bus = (*b)["parent"].str();
            }
        }
        /* The bus chain's volume and pitch (and their modulators), and a
         * transition's fade curve on each bus */
        void chain_levels(float& db, float& st) {
            if (!chain_ready) build_chain();
            const Player* fade = this;
            while (fade && !fade->fade_curves) fade = fade->context;
            for (size_t i = 0; i < chain.size(); ++i) {
                const BusStep& step = chain[i];
                float bus_db = step.volume, bus_pitch = step.pitch;
                if (step.props) properties(*step.bus, chain[i].randoms, bus_db, bus_pitch);
                db += bus_db; st += bus_pitch;
                /* a transition's fade curve is its track's: on the
                 * instruments on that track, not on the tracks mixed
                 * through it. The event's master track has one too (a
                 * step at the transition's end); through every track it
                 * cut the source at once instead of its tracks' fade over
                 * a second and held the destination silent through the
                 * lead-out (the Ceremonial Beast's stun: 4.8 s of the
                 * transition's own sounds, then everything at once;
                 * Underdocks' first fight going quiet for five seconds,
                 * rp114) */
                if (i == 0 && fade && fade->fade_owner) {
                    const Json& points = fade->fade_curves->get(step.id);
                    if (points.size()) {
                        float gain = curve_value(points, fade->fade_owner->age - fade->fade_start, 1);
                        db += gain > 0 ? (float)(20 * log10(gain)) : -80;
                    }
                }
            }
        }
        void levels(float& gain, float& ratio) {
            float db = gain_db, st = pitch_st;
            if (!event) {
                if (def_props) properties(*def, def_randoms, db, st);
                chain_levels(db, st);
            } else chain_levels(db, st);
            gain *= volume * db_gain(db); ratio *= pitch * pitch_ratio(st);
            if (fade_in > 0) gain *= clampf((float)((age - delay) / fade_in), 0, 1);
            if (releasing && release_time > 0 && !transition_release) gain *= clampf(1 - (float)((age - release_at) / release_time), 0, 1);
            if (context) context->levels(gain, ratio);
            else gain *= system->category_gain(category);
        }
        Player* instrument(const std::string& id, double offset = 0) {
            const Json& d = bank->doc["nodes"].get(id);
            if (d.is_null() || !matches(d["conditions"]) || system->random() * 100 >= d["chance"].num(100)) return NULL;
            Player* child = new Player(system, bank, &d, false, this, id);
            child->pos = offset;
            return child;
        }
        void add_instrument(const std::string& id, int box, double offset = 0) {
            Player* p = instrument(id, offset);
            if (!p) return;
            p->locked = locked || (event && box >= 0);
            children.push_back(Child(p, box, id));
        }
        /* Untriggered: an envelope's release, else a loop plays out (a
         * sound to its end, a multi's or a scatterer's last one) */
        void untrigger() {
            double r = release_length();
            if (r > 0) {
                release(r);
                return;
            }
            repeats = 0;
            untriggered = true;
            if (voice) system->mixer.finish(voice);
            for (size_t k = 0; k < children.size(); ++k) children[k].player->untrigger();
        }
        void release(double fade) {
            if (releasing) return;
            release_time = fade;
            release_at = age; releasing = true;
            if (fade <= 0) { detach(0); done = true; }
        }
        double release_length() const {
            double duration = 0;
            const Json& mods = (*def)["mods"];
            for (size_t i = 0; i < mods.size(); ++i)
                if (mods[i]["kind"].str() == "ADSR") duration = maxd(duration, mods[i]["releaseTime"].num() / 1000);
            return duration;
        }
        void select() {
            const Json& entries = (*def)["entries"];
            if (!entries.size()) return;
            const std::string& mode = (*def)["mode"].str();
            std::string selector = bank->name + ":" + key;
            int previous = system->selections.count(selector) ? system->selections[selector] : -1;
            int at = 0;
            if (mode == "PlaySequential" || mode == "GlobalSequential" || mode == "InstanceSequential") at = (previous + 1) % (int)entries.size();
            else {
                float weight = 0;
                bool exclude = mode == "SmartRandom" && entries.size() > 1;
                for (size_t i = 0; i < entries.size(); ++i) if (!exclude || (int)i != previous) weight += entries[i]["weight"].f(1);
                float pick = system->random() * weight;
                for (size_t i = 0; i < entries.size(); ++i) {
                    if (exclude && (int)i == previous) continue;
                    at = (int)i; pick -= entries[i]["weight"].f(1);
                    if (pick < 0) break;
                }
            }
            system->selections[selector] = selected = at;
            add_instrument(entries[(size_t)at]["guid"].str(), -1, pos);
            pos = 0;
        }
        double quantized(const Json& tr) const {
            const Json& q = tr["quantization"];
            const std::string& unit = q["unit"].str();
            if (unit == "None" || unit.empty()) return pos;
            double bpm = 120, origin = 0, bar = 4;
            const Json& tempos = (*def)["tempos"];
            for (size_t i = 0; i < tempos.size(); ++i) if (tempos[i]["at"].num() <= pos + EPS) {
                bpm = tempos[i]["bpm"].num(120); origin = tempos[i]["at"].num(); bar = tempos[i]["bar"].num(4);
            }
            /* the banks' units: Bar and EighthNote (FModBankParser's
             * EQuantizationUnit), times the multiplier; a bar is its time
             * signature's (The Insatiable's 3/4 bars were 4 beats long) */
            double beats = unit == "Bar" ? bar : unit == "HalfNote" ? 2 : unit == "EighthNote" ? 0.5 : unit == "SixteenthNote" ? 0.25 : 1;
            double interval = 60 / bpm * beats * q["multiplier"].num(1);
            if (interval <= 0) return pos;
            /* Within an output frame of a point counts as on it: the
             * cursor moves in whole frames (render rounds each step up to
             * the next frame), so it lands up to a frame past the point it
             * stepped to, where a tolerance of EPS took the point after:
             * a quantized transition went only when a step happened to end
             * on its point, and the Ceremonial Beast's music never reached
             * its second phase, then took it after the beast died, its
             * victory cut short (rp110). */
            double frame = 1.0 / system->mixer.rate();
            return origin + ceil((pos - origin - frame) / interval) * interval;
        }
        /* A jump at a point of the timeline (a loop's end) whose conditions
         * hold: the destination's stems (the locked boxes' sounds there)
         * get their decoders set up PREPARE_AHEAD before it, at the frames
         * they will start from. Opened at the jump, their voices waited for
         * the console's loader and then skipped what went by: the music
         * stopped and jumped after a few minutes in a room (rp108). */
        void prepare_jumps() {
            const Json& trans = (*def)["transitions"];
            const Json& boxes = (*def)["boxes"];
            for (size_t i = 0; i < trans.size(); ++i) {
                double ahead = tr_at[i] - pos;
                if (ahead < -EPS || ahead > PREPARE_AHEAD || tr_end[i] - tr_at[i] > EPS) {
                    tr_prepared[i] = 0;
                    continue;
                }
                if (tr_prepared[i] || !matches(trans[i]["conditions"])) continue;
                tr_prepared[i] = 1;
                double destination = trans[i]["to"].num();
                for (size_t b = 0; b < boxes.size(); ++b) {
                    if (!box_locked[b] || destination + EPS < box_at[b] || destination >= box_end[b] - EPS) continue;
                    const Json& node = bank->doc["nodes"].get(boxes[b]["id"].str());
                    if (node["kind"].str() != "waveform" || !matches(node["conditions"])) continue;
                    const Json& sample = node["sample"];
                    double offset = node["offset"].num() + node["seek"].num() + (destination - box_at[b]);
                    u32 frame = (u32)(offset * sample["rate"].num() + sample["frames"].num() * node["seek_percent"].num() / 100);
                    system->mixer.prepare(sample["path"].str(), frame);
                }
            }
        }
        void event_tick() {
            const Json& trans = (*def)["transitions"];
            bool allow_transitions = bridge == NULL;
            prepare_jumps();
            if (bridge) {
                double elapsed = age - bridge_start;
                double destination_at = (*bridge)["length"].num() - (*bridge)["lead_out"].num();
                if (!destination_started && elapsed + EPS >= destination_at) {
                    pos = (*bridge)["to"].num(); destination_started = true;
                    for (size_t k = 0; k < box_keys.size(); ++k) enabled[box_keys[k]] = false;
                }
                if (elapsed + EPS >= (*bridge)["length"].num()) bridge = NULL;
                else if (!destination_started) return;
            }
            /* In a transition timeline's lead-out the destination plays: its
             * own loops hold its playhead (an act's fight is a one-second
             * loop over its async stems, Underdocks' 5-6 s; the 11 s
             * transition into it has a 6.2 s lead-out). Without them the
             * playhead ran on into the fight's end, whose fades took the
             * stems to silence for five seconds before a jump brought them
             * back (rp114). A parameter's turns wait for the transition's
             * end. */
            bool lead_out = !allow_transitions && bridge && destination_started;
            /* Jump once at each source crossing. Destination boxes are sought
             * at their exact timeline offset, including pickups and tails. */
            for (size_t i = 0; (allow_transitions || lead_out) && i < trans.size(); ++i) {
                const Json& t = trans[i];
                if (lead_out && (t["conditions"].size() || t["length"].num() > EPS)) continue;
                const std::string& id = tr_keys[i];
                bool inside = pos + EPS >= tr_at[i] && pos <= tr_end[i] + EPS && matches(t["conditions"]);
                if (!inside) { transitions[id] = false; continue; }
                if (transitions[id] || quantized(t) > pos + EPS) continue;
                transitions[id] = true;
                if (system->random() * 100 >= t["chance"].num(100)) continue;
                double destination = t["to"].num();
                if (fabs(destination - pos) < EPS) continue;
                if (g_trace_plays) log_info("audio jump %s at %.2f s -> %.2f s (%s)", id.c_str(), pos, destination, key.c_str());
                /* the music's turns a parameter made (not its loops) */
                if (t["conditions"].size() && logged())
                    system->note(format("music: %s %.2f s -> %.2f s%s", context ? "its layer at" : "at", pos, destination,
                                        t["length"].num() > EPS ? format(" through a %.1f s transition", t["length"].num()).c_str() : ""));
                /* A jump into the region of an async (unlocked) instrument
                 * that is playing leaves it playing (menu_update loops its
                 * playhead inside the box of the theme it picked) */
                std::vector<int> kept;
                for (size_t k = 0; k < children.size();) {
                    if (children[k].box >= 0 && t["length"].num() <= EPS) {
                        size_t b = (size_t)children[k].box;
                        if (!box_locked[b] && destination + EPS >= box_at[b] && destination < box_end[b] - EPS) {
                            kept.push_back(children[k].box);
                            ++k;
                            continue;
                        }
                    }
                    if (children[k].box >= 0) {
                        if (t["length"].num() > EPS) {
                            Player* source = children[k].player;
                            children[k].box = -3;
                            if (t["source_fades"].size()) {
                                source->fade_curves = &t["source_fades"]; source->fade_owner = this;
                                source->fade_start = age; source->source_timeline = pos;
                                source->transition_release = true;
                            }
                            source->release(t["lead_in"].num()); ++k;
                        } else if (!box_locked[(size_t)children[k].box] && children[k].player->release_length() > EPS) {
                            /* An async instrument the playhead jumped out
                             * of plays out its envelope's release (Studio's
                             * untrigger table; a sync one stops at once): an
                             * act's stems over 2 s as an elite's jump leaves
                             * them (rp115). */
                            Player* gone = children[k].player;
                            children[k].box = -3;
                            gone->release(gone->release_length()); ++k;
                        } else {
                            children[k].player->detach(0);
                            delete children[k].player; children.erase(children.begin() + k);
                        }
                    } else ++k;
                }
                if (t["length"].num() > EPS) {
                    bridge = &t; bridge_start = age; destination_started = false;
                } else pos = destination;
                for (size_t k = 0; k < box_keys.size(); ++k) enabled[box_keys[k]] = false;
                for (size_t k = 0; k < kept.size(); ++k) enabled[box_keys[(size_t)kept[k]]] = true;
                std::string jumped = id;
                transitions.clear(); transitions[jumped] = true;
                const Json& bridge_boxes = t["boxes"];
                for (size_t k = 0; k < bridge_boxes.size(); ++k) {
                    Player* p = instrument(bridge_boxes[k]["id"].str());
                    if (p) {
                        p->delay += bridge_boxes[k]["at"].num();
                        p->cutoff = p->delay + bridge_boxes[k]["length"].num();
                        children.push_back(Child(p, -4, p->key));
                    }
                }
                if (bridge && t["length"].num() - t["lead_out"].num() > EPS) return;
                if (bridge) { pos = destination; destination_started = true; }
                break;
            }
            /* An instrument is triggered while the playhead is in its box
             * and its conditions hold, and untriggered when they stop
             * holding there (Studio's trigger behaviour): checked once at
             * the box's start, the act's ambience (one 85 s box a layer)
             * took a loop to follow Progress, and the campfire's crackle
             * (Rest and the fire lit) played on into the next room. */
            const Json& boxes = (*def)["boxes"];
            for (size_t i = 0; i < boxes.size(); ++i) {
                const Json& box = boxes[i];
                bool inside = pos + EPS >= box_at[i] && pos < box_end[i] - EPS;
                const std::string& id = box_keys[i];
                bool met = inside && matches(bank->doc["nodes"].get(box["id"].str())["conditions"]);
                if (inside && !met && enabled[id]) {
                    for (size_t k = 0; k < children.size(); ++k)
                        if (children[k].box == (int)i) children[k].player->untrigger();
                }
                if (met && !enabled[id]) {
                    size_t before = children.size();
                    add_instrument(box["id"].str(), (int)i, box_locked[i] ? pos - box_at[i] : 0);
                    if (bridge && children.size() > before) {
                        Player* destination = children.back().player;
                        if ((*bridge)["destination_fades"].size()) {
                            destination->fade_curves = &(*bridge)["destination_fades"];
                            destination->fade_owner = this; destination->fade_start = bridge_start;
                        } else destination->fade_in = (*bridge)["lead_out"].num();
                    }
                }
                enabled[id] = met;
            }
            const Json& parameter_nodes = (*def)["parameter_instruments"];
            for (size_t i = 0; i < parameter_nodes.size(); ++i) {
                const std::string& id = parameter_nodes[i].str();
                const Json& n = bank->doc["nodes"].get(id);
                bool match = matches(n["conditions"]);
                if (match && !enabled[id]) add_instrument(id, -2);
                if (!match && enabled[id]) {
                    for (size_t k = 0; k < children.size(); ++k) if (children[k].box == -2 && children[k].key == id)
                        children[k].player->release(children[k].player->release_length());
                }
                enabled[id] = match;
            }
            if (first) {
                const Json& triggered = (*def)["triggered"];
                for (size_t i = 0; i < triggered.size(); ++i) {
                    const std::string& id = triggered[i].str();
                    if (!enabled.count(id)) add_instrument(id, -1);
                }
                first = false;
            }
        }
        void tick(int depth = 0) {
            if (done || depth > 24) { done = true; return; }
            if (cutoff >= 0 && age + EPS >= cutoff) release(release_length());
            if (releasing && age >= release_at + release_time - EPS) { detach(0); done = true; return; }
            if (age + EPS < delay) return;
            if (event) event_tick();
            else if (!started) {
                started = true;
                if (kind == K_WAVEFORM) {
                    const Json& sample = (*def)["sample"];
                    float gain = 1, ratio = 1; levels(gain, ratio);
                    double offset = (*def)["offset"].num() + (*def)["seek"].num() + pos;
                    u32 frame = (u32)(offset * sample["rate"].num() + sample["frames"].num() * (*def)["seek_percent"].num() / 100);
                    voice = system->mixer.play(sample["path"].str(), gain, ratio, (u32)sample["loop_start"].num(),
                            (u32)sample["loop_end"].num(), repeats, frame, locked);
                    if (!voice) {
                        ++system->errors;
                        done = true;
                        const std::string& p = sample["path"].str();
                        if (!system->warned[p]) {
                            log_warn("audio voice not started: %s at frame %u (%s)", p.c_str(), frame, system->mixer.last_failure());
                            if (!system->described && system->mixer.active_voices() >= 64) {
                                /* the first time the voices run out: what holds them */
                                system->described = true;
                                log_warn("audio voices: %s", system->mixer.describe().c_str());
                            }
                            system->warned[p] = true;
                        }
                    } else ++system->voices_started;
                } else if (kind == K_MULTI) select();
                else if (kind == K_EVENT) {
                    const std::string& id = (*def)["event"].str();
                    Bank* b = bank;
                    const Json* e = &b->doc["events"].get(id);
                    if (e->is_null()) { b = system->bank_for(id); e = b ? &b->doc["events"].get(id) : NULL; }
                    if (e && !e->is_null()) {
                        Player* p = new Player(system, b, e, true, this, id);
                        p->locked = locked;
                        const Json& params = (*def)["params"];
                        for (size_t i = 0; i < params.keys().size(); ++i) p->values[params.keys()[i]] = params.get(params.keys()[i]).f();
                        children.push_back(Child(p, -1, id));
                    } else { ++system->errors; done = true; }
                } else if (kind == K_COMMAND) {
                    if (g_trace_plays) log_info("audio command %d %s = %g", (*def)["command"].i(), (*def)["target"].str().c_str(), (*def)["value"].num());
                    if (logged()) system->note(format("music: its timeline sets %s = %g", (*def)["target"].str().c_str(), (*def)["value"].num()));
                    if ((*def)["command"].i() == 2 && context) context->set_parameter((*def)["target"].str(), (*def)["value"].f());
                    done = true;
                }
            }
            if (!event && kind == K_SCATTERER && !untriggered && age + EPS >= next_spawn + delay) {
                int limit = (*def)["count"].i(-1);
                if ((limit < 0 || spawn_count < limit) && children.size() < (size_t)(*def)["polyphony"].i(1)) { select(); ++spawn_count; }
                next_spawn = age - delay + system->range((*def)["spawn"][(size_t)0].f(), (*def)["spawn"][1].f());
            }
            for (size_t i = 0; i < children.size();) {
                Child& c = children[i];
                if (event && c.box >= 0) {
                    size_t b = (size_t)c.box;
                    /* past its box's end: a sync instrument or a cut one
                     * stops, an async one with an envelope plays out its
                     * release (Studio's untrigger table), else to its end */
                    if (pos + EPS >= box_end[b] &&
                        (box_locked[b] || (*c.player->def)["flags"].i() & 1 || c.player->release_length() > EPS))
                        c.player->release(c.player->release_length());
                }
                c.player->tick(depth + 1);
                if (c.player->done) { delete c.player; children.erase(children.begin() + i); }
                else ++i;
            }
            if (voice) {
                if (!system->mixer.playing(voice)) { voice = 0; done = true; }
                else { float gain = 1, ratio = 1; levels(gain, ratio); system->mixer.volume(voice, gain); system->mixer.pitch(voice, ratio); }
            }
            if (!event && started && !voice && children.empty()) {
                if (kind == K_MULTI && (repeats < 0 || repeats > 0) && !releasing) {
                    if (repeats > 0) --repeats;
                    select();
                    if (!children.empty()) children.back().player->tick(depth + 1);
                } else if (kind == K_SCATTERER) {
                    if (untriggered || ((*def)["count"].i() > 0 && spawn_count >= (*def)["count"].i())) done = true;
                } else if (kind == K_SILENCE) done = age >= delay + (*def)["duration"].num();
                else done = true;
            }
            if (event && !bridge && !first && children.empty() && pos + EPS >= end_at) done = true;
        }
        void advance(double seconds) {
            age += seconds;
            for (std::map<std::string, float>::iterator i = targets.begin(); i != targets.end(); ++i) {
                const Json& parameter = bank->doc["parameters"].get(i->first);
                float& value = values[i->first];
                float speed = parameter["seekSpeed"].f();
                if (i->second < value && parameter["seekSpeedDown"].f() > 0) speed = parameter["seekSpeedDown"].f();
                float step = (float)seconds * speed;
                value = speed <= 0 ? i->second : value < i->second ? minf(value + step, i->second) : maxf(value - step, i->second);
            }
            if (event && !releasing && (!bridge || destination_started)) pos += seconds;
            for (size_t i = 0; i < children.size(); ++i) children[i].player->advance(seconds);
        }
        void ramp_levels(double seconds) {
            if (voice) {
                float gain = 1, ratio = 1; levels(gain, ratio);
                system->mixer.volume(voice, gain, seconds);
                system->mixer.pitch(voice, ratio);
            }
            for (size_t i = 0; i < children.size(); ++i) children[i].player->ramp_levels(seconds);
        }
        double boundary() const {
            double next = (double)TICK_FRAMES / system->mixer.rate();
            if (delay > age + EPS) next = mind(next, delay - age);
            if (releasing && release_at + release_time > age + EPS) next = mind(next, release_at + release_time - age);
            if (cutoff > age + EPS) next = mind(next, cutoff - age);
            if (!event && kind == K_SCATTERER && next_spawn + delay > age + EPS)
                next = mind(next, next_spawn + delay - age);
            if (voice) {
                double remaining = system->mixer.remaining(voice);
                if (remaining > EPS) next = mind(next, remaining);
            }
            if (event) {
                if (bridge) {
                    double end = bridge_start + (*bridge)["length"].num();
                    double destination = end - (*bridge)["lead_out"].num();
                    if (end > age + EPS) next = mind(next, end - age);
                    if (destination > age + EPS) next = mind(next, destination - age);
                }
                for (size_t i = 0; i < box_at.size(); ++i) {
                    double a = box_at[i], b = box_end[i];
                    if (a > pos + EPS) next = mind(next, a - pos);
                    if (b > pos + EPS) next = mind(next, b - pos);
                }
                const Json& tr = (*def)["transitions"];
                for (size_t i = 0; i < tr_at.size(); ++i) {
                    double a = tr_at[i];
                    if (a > pos + EPS) next = mind(next, a - pos);
                    else if (pos <= tr_end[i] + EPS && matches(tr[i]["conditions"])) {
                        double q = quantized(tr[i]); if (q > pos + EPS) next = mind(next, q - pos);
                    }
                }
            }
            for (size_t i = 0; i < children.size(); ++i) next = mind(next, children[i].player->boundary());
            return next;
        }
    };
    const Pack* pack;
    AudioMixer mixer;
    Json index;
    std::map<std::string, Bank*> banks;
    std::map<u32, Player*> roots;
    std::map<std::string, int> selections;
    std::map<std::string, float> globals, volumes;
    std::string preferred;
    /* the music (set_logged): its changes for the game's thread to log */
    Player* logged_root;
    std::vector<std::string> notes;
    std::map<std::string, float> logged_values;
    void note(const std::string& s) { if (notes.size() < 64) notes.push_back(s); }
    u32 rng, next_id;
    unsigned errors;
    unsigned missing;
    std::map<std::string, bool> warned;
    u64 voices_started;
    bool described; /* the voices listed once they ran out */
    /* the game's thread (cues) and the audio thread (render) */
    Mutex lock;
    Impl(const Pack* p, u32 rate) : pack(p), mixer(p, rate), logged_root(NULL), rng(0x3a97bc25u), next_id(1), errors(0), missing(0), voices_started(0), described(false) {
        read_json(pack, "audio/runtime.json", index);
    }
    ~Impl() { stop_all(0); for (std::map<std::string, Bank*>::iterator i = banks.begin(); i != banks.end(); ++i) delete i->second; }
    float random() { rng = rng * 1664525u + 1013904223u; return (rng >> 8) / 16777216.0f; }
    float range(float a, float b) { return a + (b - a) * random(); }
    Bank* load(const std::string& name) {
        if (banks.count(name)) return banks[name];
        double started = load_trace_start();
        double t0 = clock_ms();
        Bank* bank = new Bank; bank->name = name;
        if (!read_json(pack, "audio/runtime/" + name + ".json", bank->doc)) { delete bank; return NULL; }
        banks[name] = bank;
        load_traced("bank", name, started);
        /* read and parsed under the lock, the mix waiting (AudioEvents::
         * preload is the way round it): which, and how long */
        log_diag("audio: bank %s read as a sound played (%.0f ms)", name.c_str(), clock_ms() - t0);
        return bank;
    }
    Bank* bank_for(const std::string& path) {
        std::string name = index["paths"].get(path).str();
        const Json& options = index["events"].get(name.empty() ? path : name);
        if (!options.size()) return NULL;
        for (size_t i = 0; i < options.size(); ++i) if (options[i][(size_t)0].str() == preferred) return load(preferred);
        return load(options[(size_t)0][(size_t)0].str());
    }
    float category_gain(const std::string& category) const {
        float gain = 1;
        std::map<std::string, float>::const_iterator i = volumes.find("bus:/");
        if (i != volumes.end()) gain *= i->second;
        i = volumes.find(category);
        if (i != volumes.end()) gain *= i->second;
        return gain;
    }
    void stop_all(double fade) {
        for (std::map<u32, Player*>::iterator i = roots.begin(); i != roots.end(); ++i) { i->second->detach(fade); delete i->second; }
        roots.clear();
        logged_root = NULL;
        if (fade <= 0) mixer.stop_all();
    }
    /* The act's music banks stay together (act1_a1, act1_a2, act1_b1: the
     * map's and the fights' tracks switch between them; parsing one again
     * would hold the mixer up). */
    static bool same_act(const std::string& name, const std::string& preferred) {
        size_t u = preferred.find('_');
        return u != std::string::npos && name.compare(0, u + 1, preferred, 0, u + 1) == 0;
    }
    void collect_banks() {
        for (std::map<std::string, Bank*>::iterator i = banks.begin(); i != banks.end();) {
            const std::string& name = i->first;
            if (i->second->references == 0 && name != preferred && !same_act(name, preferred) && name != "Master.bank" && name != "sfx.bank" &&
                name != "ambience.bank" && name != "streams") { delete i->second; banks.erase(i++); }
            else ++i;
        }
    }
};

AudioEvents::AudioEvents(const Pack* pack, u32 rate) : impl_(new Impl(pack, rate)) {}
AudioEvents::~AudioEvents() { delete impl_; }
bool AudioEvents::available() const {
    ScopedLock lock(impl_->lock);
    return impl_->index["version"].i() == 1;
}
void AudioEvents::preload(const std::string& bank) {
    {
        ScopedLock lock(impl_->lock);
        if (bank.empty() || impl_->banks.count(bank)) return;
    }
    Impl::Bank* b = new Impl::Bank;
    b->name = bank;
    if (!read_json(impl_->pack, "audio/runtime/" + bank + ".json", b->doc)) {
        delete b;
        return;
    }
    ScopedLock lock(impl_->lock);
    if (impl_->banks.count(bank)) delete b;
    else impl_->banks[bank] = b;
}
void AudioEvents::preload_for(const std::string& path) {
    std::string bank;
    {
        ScopedLock lock(impl_->lock);
        if (path.empty()) return;
        std::string name = impl_->index["paths"].get(path).str();
        const Json& options = impl_->index["events"].get(name.empty() ? path : name);
        if (!options.size()) return;
        bank = options[(size_t)0][(size_t)0].str();
        for (size_t i = 0; i < options.size(); ++i)
            if (options[i][(size_t)0].str() == impl_->preferred) bank = impl_->preferred;
    }
    preload(bank);
}
/* The samples a definition reaches: its own, and those of the nodes its
 * strings name (an event's tracks, instruments, nested events). */
/* An event's sounds: its instruments' samples, through its nested events
 * (an event instrument's "event": in its bank's events, else another
 * bank's, left in `elsewhere`). Without the nested ones an act's music
 * kept its short pieces and its ambience only: the long stems under every
 * room of it (nested events) were read at each fight's start, half a
 * second late, and the music skipped (rp113). */
static void collect_samples(const Json& doc, const Json& n, std::vector<std::string>& out, std::set<std::string>& seen,
                            int depth, std::vector<std::string>* elsewhere) {
    if (depth > 24) return;
    if (n.is_array()) {
        /* an event's "triggered" and "parameter_instruments" list node ids
         * as plain strings: an effect's sounds were never found (its read
         * ahead read nothing, rp115) */
        for (size_t i = 0; i < n.size(); ++i) {
            if (n[i].is_string()) {
                const Json& node = doc["nodes"].get(n[i].str());
                if (node.is_object() && seen.insert(n[i].str()).second) collect_samples(doc, node, out, seen, depth + 1, elsewhere);
            } else collect_samples(doc, n[i], out, seen, depth + 1, elsewhere);
        }
        return;
    }
    if (!n.is_object()) return;
    const Json& sample = n["sample"];
    if (sample.is_object() && sample["path"].is_string() && seen.insert(sample["path"].str()).second)
        out.push_back(sample["path"].str());
    const std::vector<std::string>& keys = n.keys();
    for (size_t k = 0; k < keys.size(); ++k) {
        const Json& v = n.get(keys[k]);
        if (v.is_string()) {
            const Json& node = doc["nodes"].get(v.str());
            if (node.is_object()) {
                if (seen.insert(v.str()).second) collect_samples(doc, node, out, seen, depth + 1, elsewhere);
            } else if (keys[k] == "event" && seen.insert("event " + v.str()).second) {
                const Json& nested = doc["events"].get(v.str());
                if (nested.is_object()) collect_samples(doc, nested, out, seen, depth + 1, elsewhere);
                else if (elsewhere) elsewhere->push_back(v.str());
            }
        } else if (v.is_object() || v.is_array()) {
            collect_samples(doc, v, out, seen, depth + 1, elsewhere);
        }
    }
}

void AudioEvents::samples_of(const std::string& path, std::vector<std::string>& out) {
    ScopedLock lock(impl_->lock);
    if (path.empty()) return;
    Impl::Bank* bank = impl_->bank_for(path);
    if (!bank || !impl_->pack) return;
    std::string guid = path;
    const Json& choices = impl_->index["events"].get(path);
    for (size_t i = 0; i < choices.size(); ++i)
        if (choices[i][(size_t)0].str() == bank->name) guid = choices[i][1].str();
    std::set<std::string> seen(out.begin(), out.end());
    std::vector<std::string> elsewhere;
    collect_samples(bank->doc, bank->doc["events"].get(guid), out, seen, 0, &elsewhere);
    for (size_t i = 0; i < elsewhere.size() && i < 64; ++i) {
        Impl::Bank* other = impl_->bank_for(elsewhere[i]);
        if (other) collect_samples(other->doc, other->doc["events"].get(elsewhere[i]), out, seen, 1, &elsewhere);
    }
}

void AudioEvents::warm(const std::string& path) {
    std::vector<std::string> samples;
    samples_of(path, samples);
    for (size_t i = 0; i < samples.size(); ++i) AudioDecoder::prefetch(*impl_->pack, samples[i]);
}

void AudioEvents::warm_monsters(const std::vector<std::string>& ids, const std::vector<std::string>& sfx) {
    static const std::string root = "event:/sfx/enemy/enemy_attacks/";
    std::vector<std::string> events(sfx);
    std::set<std::string> folders;
    for (size_t i = 0; i < sfx.size(); ++i) {
        if (sfx[i].compare(0, root.size(), root) != 0) continue;
        size_t slash = sfx[i].find('/', root.size());
        if (slash != std::string::npos) folders.insert(sfx[i].substr(root.size(), slash - root.size()));
    }
    {
        ScopedLock lock(impl_->lock);
        const Json& all = impl_->index["events"];
        const std::vector<std::string>& names = all.keys();
        for (size_t i = 0; i < names.size(); ++i) {
            const std::string& name = names[i];
            if (name.compare(0, root.size(), root) != 0) continue;
            size_t slash = name.find('/', root.size());
            if (slash == std::string::npos || slash == root.size()) continue;
            std::string folder = name.substr(root.size(), slash - root.size());
            bool wanted = folders.count(folder) != 0;
            for (size_t k = 0; !wanted && k < ids.size(); ++k) wanted = ids[k].compare(0, folder.size(), folder) == 0;
            if (wanted) events.push_back(name);
        }
    }
    std::vector<std::string> samples;
    for (size_t i = 0; i < events.size(); ++i) samples_of(events[i], samples);
    if (!impl_->pack) return;
    size_t bytes = 0;
    for (size_t i = 0; i < samples.size(); ++i) {
        const PackEntry* e = impl_->pack->find(samples[i].c_str());
        if (e) bytes += e->size;
    }
    log_diag("monster sounds held: %u events, %u files, %.1f MB", (unsigned)events.size(), (unsigned)samples.size(),
             bytes / 1048576.0);
    AudioDecoder::set_held(*impl_->pack, samples);
}

void AudioEvents::prefer_bank(const std::string& bank) {
    ScopedLock lock(impl_->lock);
    impl_->preferred = bank;
}
void AudioEvents::set_trace(bool on) { g_trace_plays = on; }

u32 AudioEvents::play(const std::string& path, float volume, const Json& params) {
    if (g_trace_plays && !path.empty()) log_info("audio play %s", path.c_str());
    ScopedLock lock(impl_->lock);
    if (path.empty() || impl_->roots.size() >= 128) return 0;
    Impl::Bank* bank = impl_->bank_for(path);
    const Json* def = NULL;
    std::string guid;
    if (bank) {
        const Json& choices = impl_->index["events"].get(path);
        if (choices.size()) {
            for (size_t i = 0; i < choices.size(); ++i) if (choices[i][(size_t)0].str() == bank->name) guid = choices[i][1].str();
        } else guid = path;
        def = &bank->doc["events"].get(guid);
    } else if (impl_->pack && impl_->pack->find(resource_path(path).c_str())) {
        /* Imported MP3s are normalized to WAV by the offline converter. */
        std::string name = resource_path(path);
        if (!impl_->banks.count("streams")) { Impl::Bank* b = new Impl::Bank; b->name = "streams"; impl_->banks["streams"] = b; }
        bank = impl_->banks["streams"];
        if (!bank->streams.count(name)) {
            Json n, sample;
            n.set("kind", Json::make_string("waveform")); sample.set("path", Json::make_string(name)); n.set("sample", sample);
            bank->streams[name] = n;
        }
        def = &bank->streams[name];
        guid = name;
    }
    if (!def || def->is_null()) {
        ++impl_->missing;
        if (!impl_->warned[path]) { log_warn("audio event unavailable: %s", path.c_str()); impl_->warned[path] = true; }
        return 0;
    }
    bool event = path.compare(0, 6, "event:") == 0 || (*def)["kind"].is_null();
    Impl::Player* p = new Impl::Player(impl_, bank, def, event, NULL, guid);
    p->volume = volume;
    p->category = path.find("/music/") != std::string::npos ? "bus:/Music" : path.find("/ambience/") != std::string::npos ? "bus:/Ambience" : "bus:/SFX";
    for (size_t i = 0; i < params.keys().size(); ++i) p->set_parameter(params.keys()[i], params.get(params.keys()[i]).f());
    u32 id = impl_->next_id++;
    impl_->roots[id] = p;
    return id;
}
void AudioEvents::parameter(u32 id, const std::string& name, float value) {
    ScopedLock lock(impl_->lock);
    if (g_trace_plays) log_info("audio param %s = %g (event %u%s)", name.c_str(), value, id, impl_->roots.count(id) ? "" : ", not playing");
    if (!impl_->roots.count(id)) return;
    Impl::Player* p = impl_->roots[id];
    /* the music's: each change of what the game sets (a boss's progress
     * comes again at every change of the fight) */
    if (p == impl_->logged_root) {
        std::map<std::string, float>::iterator was = impl_->logged_values.find(name);
        if (was == impl_->logged_values.end() || was->second != value)
            impl_->note(format("music: the game sets %s = %g", name.c_str(), value));
        impl_->logged_values[name] = value;
    }
    p->set_parameter(name, value);
}
void AudioEvents::set_logged(u32 id) {
    ScopedLock lock(impl_->lock);
    impl_->logged_root = impl_->roots.count(id) ? impl_->roots[id] : NULL;
    impl_->logged_values.clear();
}
void AudioEvents::take_notes(std::vector<std::string>& out) {
    ScopedLock lock(impl_->lock);
    out.swap(impl_->notes);
    impl_->notes.clear();
}
void AudioEvents::release_banks() {
    ScopedLock lock(impl_->lock);
    impl_->preferred.clear();
    impl_->collect_banks();
}
void AudioEvents::parameter_label(u32 id, const std::string& name, const std::string& label) {
    ScopedLock lock(impl_->lock);
    if (!impl_->roots.count(id)) return;
    Impl::Player* p = impl_->roots[id];
    const Json& labels = p->bank->doc["parameters"].get(name)["labels"];
    for (size_t i = 0; i < labels.size(); ++i) if (labels[i].str() == label) { p->set_parameter(name, (float)i); return; }
}
void AudioEvents::global_parameter(const std::string& name, float value) {
    ScopedLock lock(impl_->lock);
    impl_->globals[name] = value;
}
void AudioEvents::pitch(u32 id, float ratio) {
    ScopedLock lock(impl_->lock);
    if (impl_->roots.count(id)) impl_->roots[id]->pitch = ratio;
}
void AudioEvents::stop(u32 id, double fade) {
    ScopedLock lock(impl_->lock);
    if (!impl_->roots.count(id)) return;
    Impl::Player* p = impl_->roots[id];
    if (p == impl_->logged_root) impl_->logged_root = NULL;
    p->detach(fade); delete p; impl_->roots.erase(id);
}
void AudioEvents::stop_all(double fade) {
    ScopedLock lock(impl_->lock);
    impl_->stop_all(fade);
}
bool AudioEvents::playing(u32 id) const {
    ScopedLock lock(impl_->lock);
    return impl_->roots.count(id) != 0;
}
void AudioEvents::bus_volume(const std::string& path, float volume) {
    ScopedLock lock(impl_->lock);
    impl_->volumes[path] = maxf(volume, 0);
}
void AudioEvents::render(float* out, int frames) {
    ScopedLock lock(impl_->lock);
    if (!out || frames <= 0) return;
    int cursor = 0;
    while (cursor < frames) {
        int count = frames - cursor;
        if (count > TICK_FRAMES) count = TICK_FRAMES;
        for (std::map<u32, Impl::Player*>::iterator i = impl_->roots.begin(); i != impl_->roots.end();) {
            Impl::Player* p = i->second; p->tick();
            if (p->done) { delete p; impl_->roots.erase(i++); }
            else { int boundary = (int)ceil(p->boundary() * impl_->mixer.rate() - 0.0001); if (boundary > 0 && boundary < count) count = boundary; ++i; }
        }
        double dt = (double)count / impl_->mixer.rate();
        for (std::map<u32, Impl::Player*>::iterator i = impl_->roots.begin(); i != impl_->roots.end(); ++i) {
            i->second->advance(dt); i->second->ramp_levels(dt);
        }
        impl_->mixer.render(out + cursor * 2, count);
        cursor += count;
    }
    impl_->collect_banks();
}
size_t AudioEvents::active_voices() const {
    ScopedLock lock(impl_->lock);
    return impl_->mixer.active_voices();
}
std::string AudioEvents::describe_voices() const {
    ScopedLock lock(impl_->lock);
    return impl_->mixer.describe();
}
size_t AudioEvents::active_events() const {
    ScopedLock lock(impl_->lock);
    return impl_->roots.size();
}
unsigned AudioEvents::failures() const {
    ScopedLock lock(impl_->lock);
    return impl_->errors;
}
unsigned AudioEvents::missing_events() const {
    ScopedLock lock(impl_->lock);
    return impl_->missing;
}
u64 AudioEvents::started_voices() const {
    ScopedLock lock(impl_->lock);
    return impl_->voices_started;
}
double AudioEvents::timeline(u32 id) const {
    ScopedLock lock(impl_->lock);
    return impl_->roots.count(id) ? impl_->roots[id]->pos : -1;
}
float AudioEvents::parameter_value(u32 id, const std::string& name) const {
    ScopedLock lock(impl_->lock);
    return impl_->roots.count(id) ? impl_->roots[id]->parameter(name) : 0;
}
}
