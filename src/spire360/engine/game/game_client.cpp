#include "game_client.h"
#include "../audio/game_audio.h"
#include "../core/cue_ledger.h"

#include "../scene/controls.h"
#include "../scene/node.h"
#include "../scene/scene.h"
#include "../scene/text_nodes.h"
#include "../scene/tree.h"
#include "../scene/canvas.h"
#include "../scene/particles.h"
#include "../scene/animation.h"
#include "../scene/spine_sprite.h"
#include "../spine/spine.h"
#include "../scene/value.h"
#include "combat_screen.h"
#include "bundle_select_screen.h"
#include "confirm_popup.h"
#include "ftue.h"
#include "pause_menu.h"
#include "pile_screen.h"
#include "screen_shake.h"
#include "settings_screen.h"
#include "compendium_screen.h"
#include "../scene/rich_text.h"
#include "card_select_screen.h"
#include "event_screen.h"
#include "game_over_screen.h"
#include "map_screen.h"
#include "potion_menu.h"
#include "reward_screen.h"
#include "rest_site_screen.h"
#include "rewards_screen.h"
#include "shop_screen.h"
#include "deck_previews.h"
#include "room_cues.h"
#include "top_bar.h"
#include "treasure_screen.h"
#include "crystal_sphere_screen.h"
#include "logic_link.h"
#include "loc.h"
#include "ui_util.h"

#include <algorithm>
#include <stdio.h>

namespace spire {

static std::string anim_path(const std::string& parent, Node* n, size_t index);

/* NTransition.RoomFadeOut/RoomFadeIn. The scene's gradient sweeps down
 * after 0.5 s while the backdrop reaches black over 0.6 s; the next room
 * then fades in over 0.8 s. Fast mode: no gradient, black after 0.3 s over
 * 0.3 s (Quad Out), the room back in 0.3 s. */
class RoomTransition : public Control {
public:
    explicit RoomTransition(SceneLibrary* lib)
        : phase(0), elapsed(0), held(0), last_ms(0), drawn(0), fast(false), hold(NULL), hold_owner(NULL),
          black_held(0), initial_y(-2564), gradient_height(2280) {
        flags |= NF_PROCESS;
        name = "RoomTransition";
        z_index = 4096;
        visible = false;
        const SceneFile* scene = lib->file("scenes/game.tscn");
        if (!scene) return;
        const Json& nodes = scene->doc["nodes"];
        for (size_t i = 0; i < nodes.size(); ++i) if (nodes[i]["name"].str() == "GradientTransition") {
            const Json& props = nodes[i]["props"];
            initial_y = props["offset_top"].f(-2564);
            gradient_height = 1080 + props["offset_bottom"].f(-1364) - initial_y;
            Resource* texture = lib->resolve(props["texture"], scene);
            GradientData::from(texture, gradient);
            if (texture && texture->props) {
                jv_vec2((*texture->props)["fill_from"], fill_from);
                jv_vec2((*texture->props)["fill_to"], fill_to);
            }
        }
    }
    int phase; /* 0 idle, 1 waiting to exchange rooms, 2 revealing the new room */
    double elapsed;
    double held;    /* the reveal held for the new room (s, the frames' dt) */
    double last_ms; /* clock_ms() at the last process */
    int drawn;      /* the new room's frames before its reveal */
    bool fast;
    /* the new room stays black while hold(hold_owner) says so (an act's
     * first screen while its sets and music are read: GameClient::act_black),
     * asked as it processes: a loop that processes frames without the
     * client's update in between (spire_play's settle) holds it too; it is
     * told how long (the frames' dt) it has held, the limit kept in the
     * tools' time too (spire_check's frames outrun the clock: its checks'
     * 60 simulated seconds passed first, rp113) */
    bool (*hold)(void*, double);
    void* hold_owner;
    double black_held;
    float initial_y, gradient_height;
    Vec2 fill_from, fill_to;
    GradientData gradient;
    void start_out() { phase = 1; elapsed = 0; visible = true; fast = fast_mode(); }
    void start_in() {
        phase = 2;
        elapsed = 0;
        held = 0;
        black_held = 0;
        last_ms = clock_ms();
        drawn = 0;
        visible = true;
        fast = fast_mode();
    }
    bool ready() const { return phase == 1 && elapsed >= (fast ? 0.6 : 1.1); }
    virtual void process(double dt) {
        if (phase == 0) return;
        /* The new room stays black (0.5 s at most) until it draws a frame
         * in time with nothing of it waiting for room in the GPU's memory:
         * the merchant stood in the black till his room's background came
         * (rp104). Its first draw (its textures' reads) comes after this
         * frame's process: two frames at least. Not for the run's or act's
         * preload: the room's own sounds (Neow's) began in a black that
         * lasted a second and more, the warm-up's reads holding the drive
         * from the music's (rp105). A long frame is the clock's (dt is
         * capped); the hold counts dt (tools run frames faster than the
         * clock). */
        double now = clock_ms(), gap = now - last_ms;
        last_ms = now;
        if (phase == 2 && elapsed == 0 && hold && hold(hold_owner, black_held)) {
            black_held += dt;
            return;
        }
        if (phase == 2 && elapsed == 0 && held < 0.5 && (drawn < 2 || Canvas::textures_waiting() || gap > 70)) {
            ++drawn;
            held += dt;
            return;
        }
        elapsed += dt;
        if (phase == 2 && elapsed >= (fast ? 0.3 : 0.8)) { phase = 0; visible = false; }
    }
    virtual void draw(Canvas& canvas) {
        if (!phase) return;
        float progress = fast ? tween_interpolate(TRANS_QUAD, EASE_OUT, clampf((float)((elapsed - 0.3) / 0.3), 0, 1), 0, 1, 1)
                              : clampf((float)((elapsed - 0.5) / 0.6), 0, 1);
        if (phase == 1 && !fast && gradient.valid()) {
            float y = initial_y * (1 - progress);
            std::vector<Vec2> vertices;
            std::vector<Color> colors;
            std::vector<int> indices;
            Vec2 direction = fill_to - fill_from;
            float length_sq = direction.x * direction.x + direction.y * direction.y;
            for (int i = 0; i <= 128; ++i) {
                float v = (float)i / 128;
                float t = length_sq > 0 ? ((0 - fill_from.x) * direction.x + (v - fill_from.y) * direction.y) / length_sq : 0;
                float alpha = gradient.at(clampf(t, 0, 1)).a;
                vertices.push_back(Vec2(0, y + v * gradient_height));
                vertices.push_back(Vec2(1920, y + v * gradient_height));
                colors.push_back(Color(0, 0, 0, alpha)); colors.push_back(Color(0, 0, 0, alpha));
                if (i) {
                    int k = (i - 1) * 2;
                    indices.push_back(k); indices.push_back(k + 1); indices.push_back(k + 3);
                    indices.push_back(k); indices.push_back(k + 3); indices.push_back(k + 2);
                }
            }
            canvas.draw_colored_triangles(vertices, indices, colors);
        }
        float alpha = phase == 1 ? progress : clampf(1 - (float)(elapsed / (fast ? 0.3 : 0.8)), 0, 1);
        canvas.draw_rect(Rect2(0, 0, 1920, 1080), Color(0, 0, 0, alpha));
    }
};

/* NTransition.FadeOut(0.8 s, a character's transition material): the
 * transition node (black) with the material, its threshold from 0 to 1
 * (linear), and its SimpleTransition from clear to black (Quad In), both
 * over 0.8 s; it stays black until the run's first room fades in. */
class EmbarkWipe : public Control {
public:
    EmbarkWipe(SceneLibrary* lib, const std::string& character)
        : elapsed(0), wipe_(NULL), simple_(NULL) {
        flags |= NF_PROCESS;
        name = "EmbarkWipe";
        z_index = 4096;
        wipe_ = new ColorRect();
        wipe_->color = Color(0, 0, 0, 1);
        Resource* m = lib->ext("materials/transitions/" + lower(character) + "_transition_mat.tres");
        if (m && m->kind == Resource::RES_SHADER_MATERIAL) wipe_->material = (MaterialRes*)m;
        wipe_->shader_params["threshold"] = 0;
        simple_ = new ColorRect();
        simple_->color = Color(0, 0, 0, 1);
        simple_->modulate.a = 0;
        add_child(wipe_);
        add_child(simple_);
        place(wipe_);
        place(simple_);
        place(this);
        /* Instant would skip it; without a material only the fade shows.
         * No "Loading..." over the black, as the game's embark has none:
         * the run's first screen is read while the character select shows
         * (MenuFlow) */
        if (!wipe_->material) wipe_->visible = false;
    }
    double elapsed;
    bool done() const { return elapsed >= 0.8; }
    virtual void process(double dt) {
        elapsed += dt;
        float k = clampf((float)(elapsed / 0.8), 0, 1);
        wipe_->shader_params["threshold"] = k;
        simple_->modulate.a = tween_interpolate(TRANS_QUAD, EASE_IN, k, 0, 1, 1);
    }

private:
    static void place(Control* c) {
        c->offset[SIDE_LEFT] = c->offset[SIDE_TOP] = 0;
        c->offset[SIDE_RIGHT] = 1920;
        c->offset[SIDE_BOTTOM] = 1080;
    }
    ColorRect* wipe_;
    ColorRect* simple_;
};

/* A new run opens on Neow (the first act's ancient): its layout, its room
 * and its dialogue's italic font, read while the logic makes the run (once
 * the wipe is black: a texture's read would stop it). The console read
 * them after the run was made: 1.2 s, neow.png alone 12.5 MB. */
static const char* const RUN_START_FILES[] = { "scenes/events/background_scenes/neow.tscn",
                                               "scenes/events/ancient_event_layout.tscn",
                                               "scenes/events/ancient_dialogue_line.tscn",
                                               "scenes/events/ancient_event_option_button.tscn",
                                               "scenes/ui/ancient_name_banner.tscn",
                                               "fonts/bitter_medium_italic.ttf#page0",
                                               "fonts/bitter_medium_italic.ttf#page1",
                                               "fonts/bitter_medium_italic.ttf#page2",
                                               "fonts/bitter_medium_italic.ttf#page3" };

static std::string quoted(const std::string& s) {
    std::string out = "\"";
    for (size_t i = 0; i < s.size(); ++i) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\') {
            out += '\\';
            out += (char)c;
        } else if (c < 0x20) {
            out += format("\\u%04x", c);
        } else {
            out += (char)c;
        }
    }
    return out + "\"";
}

std::string protocol_action(const char* name, const std::string& args) {
    std::string s = std::string("{\"cmd\":\"action\",\"action\":\"") + name + "\"";
    if (!args.empty()) s += ",\"args\":{" + args + "}";
    return s + "}";
}

static std::string action(const char* name, const std::string& args = std::string()) {
    return protocol_action(name, args);
}

static Choice choice(const std::string& label, const std::string& command, int card = -1, int target = -1) {
    Choice c;
    c.label = label;
    c.command = command;
    c.card = card;
    c.target = target;
    return c;
}

std::vector<Choice> GameClient::choices(const Json& d) {
    std::vector<Choice> out;
    const std::string& kind = d["decision"].str();
    if (kind == "combat_play") {
        const Json& hand = d["hand"];
        const Json& enemies = d["enemies"];
        for (size_t i = 0; i < hand.size(); ++i) {
            const Json& c = hand[i];
            if (!c["can_play"].b()) continue;
            int idx = c["index"].i();
            if (c["target_type"].str() == "AnyEnemy") {
                for (size_t t = 0; t < enemies.size(); ++t)
                    out.push_back(choice(c["name"].str() + " -> " + enemies[t]["name"].str(),
                                         action("play_card", format("\"card_index\":%d,\"target_index\":%d", idx,
                                                                    enemies[t]["index"].i())),
                                         idx, enemies[t]["index"].i()));
            } else {
                out.push_back(choice(c["name"].str(), action("play_card", format("\"card_index\":%d", idx)), idx));
            }
        }
        const Json& potions = d["player"]["potions"];
        for (size_t i = 0; i < potions.size(); ++i) {
            const Json& p = potions[i];
            int idx = p["index"].i();
            if (p["target_type"].str() == "AnyEnemy") {
                for (size_t t = 0; t < enemies.size(); ++t)
                    out.push_back(choice(p["name"].str() + " -> " + enemies[t]["name"].str(),
                                         action("use_potion", format("\"potion_index\":%d,\"target_index\":%d", idx,
                                                                     enemies[t]["index"].i()))));
            } else {
                out.push_back(choice(p["name"].str(), action("use_potion", format("\"potion_index\":%d", idx))));
            }
        }
        out.push_back(choice("End turn", action("end_turn")));
    } else if (kind == "map_select") {
        const Json& cs = d["choices"];
        for (size_t i = 0; i < cs.size(); ++i)
            out.push_back(choice(format("%s (column %d, row %d)", cs[i]["type"].str().c_str(), cs[i]["col"].i(),
                                        cs[i]["row"].i()),
                                 action("select_map_node", format("\"col\":%d,\"row\":%d", cs[i]["col"].i(), cs[i]["row"].i()))));
    } else if (kind == "event_choice" || kind == "rest_site") {
        const Json& os = d["options"];
        for (size_t i = 0; i < os.size(); ++i) {
            if (os[i]["is_locked"].b() || !os[i]["is_enabled"].b(true)) continue;
            std::string label = os[i]["title"].is_string() ? os[i]["title"].str() : os[i]["option_id"].str();
            out.push_back(choice(label, action("choose_option", format("\"option_index\":%d", os[i]["index"].i()))));
        }
        if (out.empty()) out.push_back(choice("Leave", action("leave_room")));
    } else if (kind == "treasure") {
        const std::string& stage = d["stage"].str();
        if (stage == "closed") out.push_back(choice("Open the chest", action("open_chest")));
        const Json& rs = d["relics"];
        for (size_t i = 0; stage == "open" && i < rs.size(); ++i)
            out.push_back(choice(rs[i]["title"].str(), action("pick_relic", format("\"relic_index\":%d", rs[i]["index"].i()))));
        if (stage != "closed") out.push_back(choice(stage == "open" ? "Skip" : "Proceed", action("proceed")));
    } else if (kind == "rewards") {
        const Json& rs = d["rewards"];
        for (size_t i = 0; i < rs.size(); ++i)
            out.push_back(choice(rs[i]["label"].str() + (rs[i]["skipped"].b() ? " (skipped)" : ""),
                                 action("take_reward", format("\"reward_index\":%d", rs[i]["index"].i()))));
        if (d["can_skip"].b(true) || rs.size() == 0) out.push_back(choice("Proceed", action("proceed")));
    } else if (kind == "card_reward") {
        const Json& cs = d["cards"];
        for (size_t i = 0; i < cs.size(); ++i)
            out.push_back(choice(cs[i]["name"].str(), action("select_card_reward", format("\"card_index\":%d", (int)i))));
        if (d["can_skip"].b(true)) out.push_back(choice("Skip", action("skip_card_reward")));
    } else if (kind == "bundle_select") {
        const Json& bs = d["bundles"];
        for (size_t i = 0; i < bs.size(); ++i) {
            std::string label;
            for (size_t k = 0; k < bs[i]["cards"].size(); ++k)
                label += (k ? ", " : "") + bs[i]["cards"][k]["name"].str();
            out.push_back(choice(label, action("select_bundle", format("\"bundle_index\":%d", (int)i))));
        }
    } else if (kind == "card_select") {
        /* One card at a time for now (the plain screen); multi-select comes
         * with the ported screen. */
        const Json& cs = d["cards"];
        if (d["max_select"].i(1) >= 1)
            for (size_t i = 0; i < cs.size(); ++i)
                out.push_back(choice(cs[i]["name"].str(),
                                     action("select_cards", "\"indices\":" + quoted(format("%d", (int)i)))));
        if (d["min_select"].i(1) <= 0 || cs.size() == 0) out.push_back(choice("Skip", action("skip_select")));
    } else if (kind == "crystal_sphere") {
        const Json& cells = d["cells"];
        for (size_t i = 0; i < cells.size(); ++i)
            if (cells[i]["hidden"].b())
                out.push_back(choice(format("Cell %d, %d", cells[i]["x"].i(), cells[i]["y"].i()),
                                     action("crystal_sphere_click", format("\"x\":%d,\"y\":%d", cells[i]["x"].i(), cells[i]["y"].i()))));
    } else if (kind == "shop") {
        int gold = d["player"]["gold"].i();
        static const char* const kinds[3][3] = { { "cards", "buy_card", "card_index" },
                                                 { "relics", "buy_relic", "relic_index" },
                                                 { "potions", "buy_potion", "potion_index" } };
        for (int k = 0; k < 3; ++k) {
            const Json& items = d[kinds[k][0]];
            for (size_t i = 0; i < items.size(); ++i)
                if (items[i]["is_stocked"].b(true) && items[i]["cost"].i(1 << 30) <= gold)
                    out.push_back(choice(format("%s (%d gold)", items[i]["name"].str().c_str(), items[i]["cost"].i()),
                                         action(kinds[k][1], format("\"%s\":%d", kinds[k][2], items[i]["index"].i()))));
        }
        out.push_back(choice("Leave", action("leave_room")));
    } else if (kind != "game_over") {
        out.push_back(choice("Proceed", action("proceed")));
    }
    return out;
}

GameClient::GameClient(SceneLibrary* lib, SceneTree* tree, LogicLink* link)
    : lib_(lib), tree_(tree), link_(link), potions_(lib), screen_(NULL), combat_(NULL), ported_(NULL), room_(NULL), behind_(NULL), reward_focus_(0), shop_open_(false), shop_index_(0), hand_focus_(-1), hand_focus_floor_(-1), target_(-1), last_target_(-1), script_at_(0), focus_(0), waiting_(true), ready_(false), auto_(false), auto_until_(0), menu_requested_(false),
      rng_(1), decisions_(0), errors_(0), want_characters_(false), characters_version_(0), transition_(NULL), wipe_(NULL), deck_previews_(NULL), event_finishing_(false), reward_press_(false), fade_after_finishing_(false), shop_auto_(false),
      answers_(0), pause_(NULL), pause_node_(NULL), piles_(NULL), piles_node_(NULL), map_view_(NULL),
      settings_version_(0), language_version_(0), settings_screen_(NULL), settings_node_(NULL), compendium_(NULL), compendium_node_(NULL),
      piles_button_(0), piles_asked_(false),
      confirm_(NULL), confirm_node_(NULL), quitting_(false), plain_(false) {
    act_hold_at_ = -1;
    act_share_ = -1;
    phase_at_ = -1;
    shop_hand_ = false;
    shop_hand_t_ = 0;
    ftue_ = NULL;
    ftue_node_ = NULL;
    ftue_frames_ = 0;
    combat_rules_wait_ = false;
    ftue_end_turns_ = ftue_cards_played_ = 0;
    ftue_potions_ = -1;
}

GameClient::~GameClient() {
    close_ftue();
    delete compendium_; /* before its node: its open screen's node is under it */
    if (compendium_node_) {
        if (compendium_node_->parent) compendium_node_->parent->remove_child(compendium_node_);
        delete compendium_node_;
    }
    if (settings_node_) {
        if (settings_node_->parent) settings_node_->parent->remove_child(settings_node_);
        delete settings_node_;
    }
    delete settings_screen_;
    close_pause();
    close_piles();
    if (transition_) {
        if (transition_->parent) transition_->parent->remove_child(transition_);
        delete transition_;
    }
    if (wipe_) {
        if (wipe_->parent) wipe_->parent->remove_child(wipe_);
        delete wipe_;
    }
    if (deck_previews_) {
        Node* layer = deck_previews_->layer();
        if (layer->parent) layer->parent->remove_child(layer);
        delete layer;
        delete deck_previews_;
    }
    if (screen_) {
        screen_->parent->remove_child(screen_);
        delete screen_;
    }
    delete combat_;
    delete ported_;
    delete room_;
    delete behind_;
}

void GameClient::start_run(const std::string& character, const std::string& seed) {
    MapScreen::clear_drawings();
    std::string cmd = "{\"cmd\":\"start_run\",\"character\":" + quoted(character) + ",\"seed\":" + quoted(seed) + "}";
    if (ready_) send(cmd);
    else pending_start_ = cmd; /* sent after the logic's "ready" */
}

void GameClient::start_game_run(const std::string& character, int ascension, const std::string& seed) {
    MapScreen::clear_drawings();
    std::string cmd = "{\"cmd\":\"start_game_run\",\"character\":" + quoted(character) + format(",\"ascension\":%d", ascension);
    if (!seed.empty()) cmd += ",\"seed\":" + quoted(seed);
    queue_or_send(cmd + "}");
}

void GameClient::continue_run() {
    MapScreen::clear_drawings(); /* the save keeps no drawings here */
    queue_or_send("{\"cmd\":\"continue_run\"}");
}

void GameClient::request(const std::string& command) { queue_or_send(command); }

bool GameClient::take_answer(Json* out) {
    if (unread_.empty()) return false;
    *out = unread_.front();
    unread_.erase(unread_.begin());
    return true;
}

void GameClient::queue_or_send(const std::string& command) {
    if (ready_) send(command);
    else queued_.push_back(command);
}

void GameClient::request_characters() {
    if (ready_) send("{\"cmd\":\"characters\"}");
    else want_characters_ = true; /* sent after the logic's "ready" */
}

void GameClient::send(const std::string& command) {
    if (ported_ && decision_["decision"].str() == "map_select") {
        std::string error;
        Json cmd = Json::parse(command.c_str(), command.size(), &error);
        if (cmd["action"].str() == "select_map_node") {
            if (lib_->audio()) lib_->audio()->ui("event:/sfx/ui/map/map_select");
            ((MapScreen*)ported_)->begin_travel(cmd["args"]["col"].i(), cmd["args"]["row"].i());
            start_room_transition();
        }
    }
    waiting_ = true;
    /* last_error: what the last command (not the retry after it) did */
    if (command != "{\"cmd\":\"get_state\"}") error_.clear();
    if (!link_->send(command)) error_ = "the logic is not running";
}

unsigned GameClient::next_rand() {
    rng_ = rng_ * 1103515245u + 12345u;
    return (rng_ >> 8) & 0xFFFFFF;
}

bool GameClient::busy() const {
    return waiting_ || !finishing_.is_null() || (combat_ && combat_->busy()) || (room_ && room_->busy()) ||
           (ported_ && ported_->busy()) || (transition_ && transition_->phase != 0);
}

void GameClient::embark_wipe(const std::string& character) {
    end_embark_wipe();
    /* CharacterModel.CharacterTransitionSfx: wipe_<id> (the Defect, the
     * Necrobinder and the Regent use the Ironclad's: the Regent's has no
     * event, its embark was silent, rp115) */
    std::string id = lower(character);
    bool own = id == "ironclad" || id == "silent";
    if (lib_->audio()) lib_->audio()->ui("event:/sfx/ui/wipe_" + (own ? id : std::string("ironclad")));
    wipe_ = new EmbarkWipe(lib_, character);
    tree_->root()->add_child(wipe_);
}

/* The fights the map leads to (the logic's upcoming: the act's next normal
 * and elite encounters, the boss once its room is offered): their monsters'
 * scenes, skeletons and pages, and their sounds, read and made while the
 * map is shown. Each fight's first frame read and made them (0.3-1 s on the
 * console, rp112), the game's own PreloadManager.LoadRoomCombatAssets
 * reading them as the room opens. */
void GameClient::warm_upcoming(const Json& d) {
    const Json& up = d["upcoming"];
    if (!up.is_object()) return;
    bool boss_next = false;
    const Json& choices = d["choices"];
    for (size_t i = 0; i < choices.size(); ++i)
        if (choices[i]["type"].str() == "Boss") boss_next = true;
    Json paths = Json::make_array();
    std::vector<std::string> monsters, sfx;
    static const char* const kinds[] = { "monster", "elite", "boss" };
    for (int k = 0; k < 3; ++k) {
        if (k == 2 && !boss_next) continue;
        const Json& e = up[kinds[k]];
        for (size_t i = 0; i < e["assets"].size(); ++i) paths.append(e["assets"][i]);
        for (size_t i = 0; i < e["monsters"].size(); ++i) monsters.push_back(e["monsters"][i].str());
        for (size_t i = 0; i < e["sfx"].size(); ++i) sfx.push_back(e["sfx"][i].str());
    }
    if (paths.size()) lib_->warm(paths);
    if (lib_->audio()) {
        if (!monsters.empty()) lib_->audio()->warm_monsters(monsters, sfx);
        if (boss_next) lib_->audio()->boss_ahead(up["boss"]["music"].str());
    }
}

std::vector<std::string> GameClient::run_start_files() {
    return std::vector<std::string>(RUN_START_FILES, RUN_START_FILES + sizeof(RUN_START_FILES) / sizeof(RUN_START_FILES[0]));
}

void GameClient::warm_run_start() {
    lib_->warm_first(std::vector<std::string>(RUN_START_FILES,
                                              RUN_START_FILES + sizeof(RUN_START_FILES) / sizeof(RUN_START_FILES[0])));
}

bool GameClient::embark_wiping() const { return wipe_ && !wipe_->done(); }

bool GameClient::music_reading() const { return lib_->audio() && lib_->audio()->music_reading(); }

/* An act's first screen stays black (its fade's) while the act's sets are
 * read ahead and its music is read, ACT_WAIT_MS from its decision at most:
 * the warm-up takes a larger share meanwhile, as behind the embark's. */
bool GameClient::act_black_thunk(void* self, double held) { return ((GameClient*)self)->act_black(held); }

bool GameClient::act_black(double held) {
    if (act_hold_at_ < 0) return false;
    double waited = clock_ms() - act_hold_at_;
    bool busy = warming() || music_reading();
    if (busy && waited < ACT_WAIT_MS && held * 1000 < ACT_WAIT_MS) {
        if (act_share_ < 0) {
            act_share_ = lib_->warm_share();
            lib_->set_warm_share(ACT_WARM_MS);
        }
        return true;
    }
    log_diag("act start: the black held %.0f ms after its decision%s", waited,
             busy ? " (still reading: shown at the limit)" : "");
    act_hold_at_ = -1;
    if (act_share_ >= 0) {
        lib_->set_warm_share(act_share_);
        act_share_ = -1;
    }
    return false;
}

bool GameClient::warming() const { return lib_->warming(); }

void GameClient::end_embark_wipe() {
    if (!wipe_) return;
    if (wipe_->parent) wipe_->parent->remove_child(wipe_);
    delete wipe_;
    wipe_ = NULL;
    /* NTransition.RoomFadeIn: the first room from black */
    if (!transition_) transition_ = new RoomTransition(lib_);
    if (!transition_->parent) tree_->root()->add_child(transition_);
    transition_->start_in();
}

/* No embark wipe or room transition hiding the screen: the room's reveal
 * has begun (its hold for the first frames over) or there is none. The
 * wipe's black stays while the run's first screen is read (MenuFlow), the
 * wipe itself done. */
bool GameClient::room_showing() const {
    if (wipe_) return false;
    return !transition_ || transition_->phase == 0 || (transition_->phase == 2 && transition_->elapsed > 0);
}

/* A decision's step sounds, now or at its room's reveal. */
void GameClient::play_step_sounds(const Json& steps) {
    if (!lib_->audio() || steps.size() == 0) return;
    if (room_showing() && held_sounds_.is_null()) {
        lib_->audio()->steps(steps);
        return;
    }
    if (held_sounds_.is_null()) held_sounds_ = Json::make_array();
    for (size_t i = 0; i < steps.size(); ++i) held_sounds_.append(steps[i]);
}

void GameClient::start_room_transition() {
    if (!transition_) transition_ = new RoomTransition(lib_);
    transition_->hold = act_black_thunk;
    transition_->hold_owner = this;
    if (!transition_->parent) tree_->root()->add_child(transition_);
    transition_->start_out();
}

static Json sold_out(const Json& shop, const Json& steps);

/* the client whose update runs (its screens' phase_mark calls) */
static GameClient* g_updating = NULL;
static void mark_phase(const char* what) {
    if (g_updating) g_updating->phase(what);
}

/* update_profile: the time since the last mark, under what's name */
void GameClient::phase(const char* what) {
    if (phase_at_ < 0) return;
    double now = load_trace_start();
    if (now - phase_at_ >= 0.5)
        update_profile_ += format("%s%s %.1f", update_profile_.empty() ? "" : ", ", what, now - phase_at_);
    phase_at_ = now;
}

void GameClient::update(const PadState& pad) {
    if (!held_audio_.is_null() && room_showing()) {
        if (lib_->audio()) lib_->audio()->decision(held_audio_);
        held_audio_ = Json();
    }
    if (!held_sounds_.is_null() && room_showing()) {
        if (lib_->audio()) lib_->audio()->steps(held_sounds_);
        held_sounds_ = Json();
    }
    if (ported_ && room_showing()) ported_->room_shown();
    std::string line;
    g_trace_step = "client: logic answers";
    update_profile_.clear();
    phase_at_ = load_trace_start();
    g_updating = this;
    set_phase_mark(phase_at_ >= 0 ? mark_phase : NULL);
    Json msg;
    std::string err;
    /* NCharacterSelectScreen awaits its FadeOut before StartNewSingleplayer-
     * Run: the run's first answer waits for the embark's wipe to end (its
     * first screen made mid-wipe, a 2 s frame on the console, stopped the
     * wipe halfway, rp114) */
    while (!embark_wiping() && link_->poll_message(line, msg, err)) {
        phase("read and parse");
        if (!err.empty()) {
            log_warn("logic: unreadable line (%s)", err.c_str());
            continue;
        }
        const std::string& type = msg["type"].str();
        if (type == "ready") {
            ready_ = true;
            waiting_ = false;
            if (want_characters_) {
                want_characters_ = false;
                send("{\"cmd\":\"characters\"}");
            }
            if (!pending_start_.empty()) {
                send(pending_start_);
                pending_start_.clear();
            }
            for (size_t i = 0; i < queued_.size(); ++i) send(queued_[i]);
            queued_.clear();
            request_settings();
        } else if (type == "characters") {
            waiting_ = false;
            characters_ = msg;
            ++characters_version_;
        } else if (type == "decision") {
            waiting_ = false;
            /* PreloadManager's sets of a run or an act starting */
            if (msg["preload"].size()) lib_->warm(msg["preload"]);
            if (msg["decision"].str() == "map_select") warm_upcoming(msg);
            bool changed_room = !decision_.is_null() && msg["decision"].str() != "map_select" &&
                msg["context"]["total_floor"].i() != decision_["context"]["total_floor"].i();
            /* the same floor's room changes the game fades through black
             * too: an event's fight (RunManager.EnterRoomWithoutExiting-
             * CurrentRoom, fadeToBlack unless the event is laid out as a
             * fight), and back to the event once it is won
             * (ResumePreviousRoom); they cut straight across (the
             * Battleworn Dummy) */
            const std::string& was_room = decision_["context"]["room_type"].str();
            const std::string& now_room = msg["context"]["room_type"].str();
            bool same_floor = !decision_.is_null() &&
                msg["context"]["total_floor"].i() == decision_["context"]["total_floor"].i();
            bool was_fight = was_room == "Monster" || was_room == "Elite" || was_room == "Boss";
            bool now_fight = now_room == "Monster" || now_room == "Elite" || now_room == "Boss";
            bool event_fight = same_floor && decision_["decision"].str() == "event_choice" &&
                decision_["layout"].str() != "Combat" && msg["decision"].str() == "combat_play" && now_fight;
            bool back_to_event = same_floor && was_fight && now_room == "Event";
            /* the fight's last steps (its killing blow) first: the fade
             * back to the event comes after them (show's finishing) */
            if (back_to_event && combat_ && decision_["decision"].str() == "combat_play" && msg["steps"].size() > 0)
                back_to_event = false;
            /* An act's first screen (its PreloadManager set with it):
             * RunManager.EnterAct fades out, reads the act's assets behind
             * the black (SetActInternal), then fades in; it was a cut to
             * the new act's map, its first frames reading them (rp113).
             * Not the run's first: the embark's black is over it. */
            bool act_start = msg["preload"].size() > 0 && !decision_.is_null() && !wipe_;
            if (act_start) act_hold_at_ = clock_ms();
            if ((!transition_ || transition_->phase == 0) && (changed_room || event_fight || back_to_event || act_start))
                start_room_transition();
            if (transition_ && transition_->phase == 1) transition_pending_ = msg;
            else {
                g_trace_step = "client: show";
                show(msg);
                g_trace_step = "client: logic answers";
            }
        } else if (type == "settings") {
            apply_settings(msg);
        } else if (type == "ftues") {
            /* the profile's FTUEs left (those marked here stay seen) */
            ftues_.clear();
            const Json& l = msg["ftues"];
            for (size_t i = 0; i < l.size(); ++i)
                if (std::find(ftues_marked_.begin(), ftues_marked_.end(), l[i].str()) == ftues_marked_.end())
                    ftues_.push_back(l[i].str());
        } else if (compendium_ && CompendiumScreen::is_answer(type)) {
            compendium_->set_answer(msg);
        } else if (type == "map_view") {
            waiting_ = false;
            if (piles_asked_) open_map_view(msg);
            piles_asked_ = false;
        } else if (type == "pile") {
            /* view_pile's answer: the pile screen (a query, not a step) */
            waiting_ = false;
            if (piles_asked_) open_piles(msg);
            piles_asked_ = false;
        } else if (type == "error") {
            error_ = msg["message"].str();
            log_warn("logic: %s", error_.c_str());
            if (decision_.is_null()) {
                /* A menu command failed: its answer. */
                waiting_ = false;
                answer_ = msg;
                ++answers_;
                unread_.push_back(msg);
            } else if (++errors_ < 25) {
                /* Ask for the current decision again (as random_runs does). */
                send("{\"cmd\":\"get_state\"}");
            } else {
                waiting_ = false;
            }
        } else {
            /* main_menu, profiles, timeline, ...: a menu command's answer. */
            waiting_ = false;
            answer_ = msg;
            ++answers_;
            unread_.push_back(msg);
            /* a profile's prefs came with its menu */
            if (type == "main_menu") {
                request_settings();
                send_query("{\"cmd\":\"ftues\"}");
            }
            if (quitting_ && type == "main_menu") {
                quitting_ = false;
                menu_requested_ = true;
            }
        }
    }
    if (transition_ && transition_->phase == 1 && !transition_pending_.is_null() && transition_->ready()) {
        Json next = transition_pending_;
        transition_pending_ = Json();
        show(next);
        transition_->start_in();
        tree_->root()->remove_child(transition_); tree_->root()->add_child(transition_);
        return;
    }
    if (transition_ && transition_->phase != 0) return;
    if (ftue_) {
        /* auto play reads it a second and a half (not while it has
         * stopped for a test's presses) */
        ++ftue_frames_;
        bool autoplaying = auto_ && (auto_until_ <= 0 || decisions_ < auto_until_);
        if (ftue_->input(pad) || (autoplaying && ftue_frames_ > 90)) close_ftue();
        return;
    }
    if (combat_ && combat_->take_shuffle()) {
        /* CardPileCmd.ShuffleFtueCheck: the piles over the backstop */
        std::vector<CanvasItem*> piles;
        piles.push_back(screen_item("DrawPile"));
        piles.push_back(screen_item("DiscardPile"));
        open_ftue("shuffle_ftue", piles);
        if (!ftue_) combat_->set_paused(false);
        return;
    }
    if (shop_auto_ && ported_) {
        /* the top bar follows the shop's purchases */
        std::string kind, id;
        while (((ShopScreen*)ported_)->take_bought(&kind, &id)) auto_bar(kind, id);
    }
    if (!finishing_.is_null()) {
        /* The killing blow is playing: then the decision after it. */
        if ((room_ && room_->busy()) || (combat_ && combat_->busy())) return;
        if (shop_auto_ && ported_ && ported_->busy()) return;
        if (shop_auto_) {
            /* the room behind what comes next, sold out; its top bar as it
             * stands (nothing to fly in again) */
            shop_auto_ = false;
            last_shop_ = sold_out(last_shop_, auto_steps_);
            decision_.set("player", auto_player_);
            auto_steps_ = Json();
        }
        if (event_finishing_ && ported_ && ((EventScreen*)ported_)->room_playing()) return;
        if (combat_ && finishing_["decision"].str() == "rewards" &&
            !combat_->rewards_ready(finishing_["context"]["room_type"].str() == "Boss"))
            return;
        event_finishing_ = false;
        Json d = finishing_;
        finishing_ = Json();
        d.set("steps", Json()); /* already played on the persistent room */
        if (fade_after_finishing_) {
            fade_after_finishing_ = false;
            start_room_transition();
            transition_pending_ = d;
            return;
        }
        g_trace_step = "client: show after the steps";
        show(d);
        return;
    }
    if (waiting_ || decision_.is_null()) {
        /* A reward taken while the last one's answer comes: taken once it
         * has (each press takes one, as NRewardButton's: the second of two
         * quick golds was lost, rp104) */
        if (waiting_ && (pad.pressed & PadState::A) && decision_["decision"].str() == "rewards") reward_press_ = true;
        return;
    }
    if (combat_ && combat_->take_end_turn_long_press()) {
        if (!ftue_instead(action("end_turn"))) send(action("end_turn"));
        return;
    }
    bool queue = play_queue_open();
    if (combat_ && combat_->busy() && !queue) return;
    if (room_ && room_->busy()) return;
    if (ported_ && ported_->busy()) return;
    if (!queue && (check_ftues(pad) || ftue_)) return;
    g_trace_step = "client: input";
    if (!queue && auto_ && (auto_until_ <= 0 || decisions_ < auto_until_)) choose_automatically();
    else {
        PadState now = pad;
        if (reward_press_ && decision_["decision"].str() == "rewards") now.pressed |= PadState::A;
        reward_press_ = false;
        handle_input(now);
    }
}

/* NCardPlayQueue: while the last command's steps still play, the hand
 * takes the next plays (NPlayerHand.AreCardActionsAllowed: from the start
 * of the player's turn in them). Auto play waits for the steps. */
bool GameClient::play_queue_open() const {
    return combat_ && combat_->busy() && !auto_playing() && !waiting_ && decision_["decision"].str() == "combat_play" &&
           combat_->accepts_play();
}

/* The decision's card for hand holder i (by Steps id: while steps play,
 * the hand shown and the decision's may differ); NULL: not in the logic's
 * hand any more. */
const Json* GameClient::hand_card(int holder) const {
    int id = combat_ ? combat_->card_id(holder) : -1;
    const Json& hand = decision_["hand"];
    for (size_t i = 0; id >= 0 && i < hand.size(); ++i)
        if (hand[i]["instance_id"].i(-2) == id) return &hand[i];
    if (id < 0 && holder >= 0 && holder < (int)hand.size()) return &hand[(size_t)holder];
    return NULL;
}

/* The finished Crystal Sphere under its rewards (behind_), changing from
 * the state before. */
Node* GameClient::crystal_sphere_behind(const Json& sphere, const Json& before) {
    std::string err;
    CrystalSphereScreen* s = new CrystalSphereScreen(lib_);
    s->set_previous(before);
    behind_ = s;
    Node* n = s->build(sphere, &err);
    if (!n) {
        log_warn("crystal sphere screen: %s", err.c_str());
        delete behind_;
        behind_ = NULL;
    }
    return n;
}

/* What shows behind an overlay screen (rewards, card reward): the fight's
 * room after it (aftermath: the player's state as it is now), else the
 * event's room; NULL for none. */
/* NPlayerHand.SelectCards: a card_select from the hand runs on the fight
 * itself (the combat screen in its selection mode). */
class HandSelectScreen : public RunScreen {
public:
    explicit HandSelectScreen(CombatScreen* combat) : combat_(combat) {}
    virtual Node* build(const Json& d, std::string*) {
        combat_->begin_hand_select(d);
        return combat_->root_node();
    }
    virtual std::string input(const PadState& pad) { return combat_->hand_select_input(pad); }

private:
    CombatScreen* combat_;
};

Node* GameClient::overlay_background(const Json& d, bool aftermath) {
    std::string err;
    /* NCrystalSphereScreen stays under the rewards it gives, as it is. */
    if (d["crystal_sphere"].is_object()) return crystal_sphere_behind(d["crystal_sphere"], d["crystal_sphere"]);
    const std::string& rt = d["context"]["room_type"].str();
    bool in_fight = rt == "Monster" || rt == "Elite" || rt == "Boss";
    if (room_ && room_->root_node() && !room_->root_node()->parent) {
        if (aftermath) room_->show_aftermath(d["player"]);
        return room_->root_node();
    }
    /* a selection during a fight carries the fight as it is (the hand it
     * selects from, the enemies): newer than the last combat decision */
    const Json& fight = in_fight && d["fight"].is_object() ? d["fight"] : last_combat_;
    if (in_fight && !fight.is_null()) {
        if (&fight != &last_combat_) last_combat_ = fight;
        room_ = new CombatScreen(lib_);
        if (aftermath) room_->set_aftermath(d["player"]);
        return room_->build(last_combat_, &err);
    }
    if (in_fight && d["room_view"].is_object()) {
        /* CombatRoom.StartPreFinishedCombat (a continued run): the room in
         * FinishedCombat mode, its background and the player, no enemies */
        Json room = d;
        room.set("view", d["room_view"]);
        room_ = new CombatScreen(lib_);
        room_->set_aftermath(d["player"]);
        Node* n = room_->build(room, &err);
        if (!n) {
            delete room_;
            room_ = NULL;
        }
        return n;
    }
    if (rt == "RestSite" && !last_rest_.is_null()) {
        /* The rest site as it was (the smith's upgrade, a relic's choice). */
        RestSiteScreen* r = new RestSiteScreen(lib_);
        r->set_passive();
        behind_ = r;
        Node* n = behind_->build(last_rest_, &err);
        if (!n) {
            delete behind_;
            behind_ = NULL;
        }
        return n;
    }
    if (rt == "Shop" && !last_shop_.is_null()) {
        /* The card removal: over the shop, its inventory open. */
        ShopScreen* sh = new ShopScreen(lib_);
        sh->set_state(true, "removal", 0);
        sh->set_behind();
        behind_ = sh;
        Node* n = behind_->build(last_shop_, &err);
        if (!n) {
            delete behind_;
            behind_ = NULL;
        }
        return n;
    }
    if (rt == "Event" && !last_event_.is_null()) {
        EventScreen* event = new EventScreen(lib_);
        event->set_room_portrait(event_portrait_);
        event->set_behind();
        behind_ = event;
        Node* n = behind_->build(last_event_, &err);
        if (!n) {
            delete behind_;
            behind_ = NULL;
        }
        return n;
    }
    return NULL;
}

/* NPlayerHand's focus through a response that starts a player turn, its
 * holders as the cues take them out and add them: a focused card that
 * leaves gives the focus to the one at its index (DefaultFocusedControl,
 * _lastFocusedHolderIdx), an emptied hand to the first card added
 * (AddCardHolder with the container focused), and it stays on its card as
 * others come (Bolas back before the draw; a retained card, where the last
 * turn's index put it anywhere). The focused card's index in the new hand
 * (-1: none); -2 without a new turn. */
static int focus_through_turn(const Json& before, const Json& d, int focus) {
    std::vector<int> hand;
    for (size_t i = 0; i < before["hand"].size(); ++i) hand.push_back(before["hand"][i]["instance_id"].i(-1));
    int last = focus;
    int focused = focus >= 0 && focus < (int)hand.size() ? hand[(size_t)focus] : -1;
    bool turn = false;
    const Json& steps = d["steps"];
    for (size_t i = 0; i < steps.size(); ++i)
        for (size_t k = 0; k < steps[i].size(); ++k) {
            const Json& c = steps[i][k];
            const std::string& t = c["t"].str();
            if (t == "round") turn = true;
            else if (t == "hand") {
                hand.clear();
                for (size_t j = 0; j < c["cards"].size(); ++j) hand.push_back(c["cards"][j].i(-1));
            } else if (t == "card") {
                int id = c["card"].i(-1);
                if (c["from"].str() == "hand") {
                    for (size_t j = 0; j < hand.size(); ++j)
                        if (hand[j] == id) {
                            hand.erase(hand.begin() + (long)j);
                            break;
                        }
                    if (id == focused) {
                        if (hand.empty()) focused = -1;
                        else {
                            last = last < 0 ? 0 : last >= (int)hand.size() ? (int)hand.size() - 1 : last;
                            focused = hand[(size_t)last];
                        }
                    }
                } else if (c["to"].str() == "hand") {
                    hand.push_back(id);
                    if (focused < 0) {
                        focused = id;
                        last = (int)hand.size() - 1;
                    }
                }
            }
        }
    if (!turn) return -2;
    const Json& now = d["hand"];
    for (size_t i = 0; i < now.size(); ++i)
        if (now[i]["instance_id"].i(-2) == focused) return (int)i;
    if (now.size() == 0) return -1;
    return last < 0 ? 0 : last >= (int)now.size() ? (int)now.size() - 1 : last;
}

/* The first cue of that type in the decision's steps; NULL: none. */
static const Json* cue_of(const Json& d, const char* type) {
    for (size_t i = 0; i < d["steps"].size(); ++i)
        for (size_t k = 0; k < d["steps"][i].size(); ++k)
            if (d["steps"][i][k]["t"].str() == type) return &d["steps"][i][k];
    return NULL;
}

/* A shop's decision whose steps buy its items by themselves
 * (LordsParasol.PurchaseEverything's auto merchant_purchase cues). */
static bool auto_shop(const Json& d) {
    if (d["context"]["room_type"].str() != "Shop") return false;
    for (size_t i = 0; i < d["steps"].size(); ++i)
        for (size_t k = 0; k < d["steps"][i].size(); ++k) {
            const Json& c = d["steps"][i][k];
            if (c["t"].str() == "merchant_purchase" && c["auto"].b() && c["kind"].str() != "removal") return true;
        }
    return false;
}

/* The shop's decision with what the auto purchases bought sold. */
static Json sold_out(const Json& shop, const Json& steps) {
    Json out = shop;
    static const char* const kinds[3][2] = { { "card", "cards" }, { "relic", "relics" }, { "potion", "potions" } };
    for (int n = 0; n < 3; ++n) {
        const Json& list = shop[kinds[n][1]];
        Json sold = Json::make_array();
        for (size_t i = 0; i < list.size(); ++i) {
            Json e = list[i];
            for (size_t g = 0; g < steps.size(); ++g)
                for (size_t k = 0; k < steps[g].size(); ++k) {
                    const Json& c = steps[g][k];
                    if (c["t"].str() == "merchant_purchase" && c["kind"].str() == kinds[n][0] &&
                        c["index"].i(-1) == e["index"].i((int)i))
                        e.set("is_stocked", Json::make_bool(false));
                }
            sold.append(e);
        }
        out.set(kinds[n][1], sold);
    }
    return out;
}

/* The top bar as the auto purchases fill it: the item just bought joins
 * auto_player_ (the entry the decision after them has for it), the bar
 * rebuilt from the player before (a relic or potion flies in from its
 * slot: ShopScreen::purchased; the deck count bumps). */
void GameClient::auto_bar(const std::string& kind, const std::string& id) {
    Json before = auto_player_;
    const Json& last = finishing_["player"];
    if (kind == "card") {
        auto_player_.set("deck_size", Json::make_number(auto_player_["deck_size"].i() + 1));
    } else {
        const char* key = kind == "relic" ? "relics" : "potions";
        Json list = auto_player_[key];
        int have = 0, seen = 0;
        for (size_t i = 0; i < list.size(); ++i)
            if (list[i]["id"].str() == id) ++have;
        for (size_t i = 0; i < last[key].size(); ++i) {
            if (last[key][i]["id"].str() != id || seen++ < have) continue;
            list.append(last[key][i]);
            break;
        }
        auto_player_.set(key, list);
    }
    if (!screen_) return;
    Node* old = screen_->get_node("TopBarLayer");
    if (old) {
        screen_->remove_child(old);
        delete old;
    }
    Json state = finishing_;
    state.set("player", auto_player_);
    Node* bar = make_top_bar(lib_, state, false, before);
    if (bar) screen_->add_child(bar);
}

/* A cue of that type in the decision's steps (not marked). */
static bool any_cue(const Json& d, const char* type) {
    for (size_t i = 0; i < d["steps"].size(); ++i)
        for (size_t k = 0; k < d["steps"][i].size(); ++k)
            if (d["steps"][i][k]["t"].str() == type) return true;
    return false;
}

/* A cue of that type in the decision's steps (marked used). */
static bool has_cue(const Json& d, const char* type) {
    bool found = false;
    for (size_t i = 0; i < d["steps"].size(); ++i)
        for (size_t k = 0; k < d["steps"][i].size(); ++k)
            if (d["steps"][i][k]["t"].str() == type) {
                CueLedger::used(d["steps"][i][k]);
                found = true;
            }
    return found;
}

void GameClient::show(const Json& d) {
    errors_ = 0; /* the retries after an error count per decision */
    /* A fight whose first decision is a selection from the hand (an Imbued
     * card played at its start: Nightmare's pick; Gambling Chip): the fight
     * as its first turn shows it (the draws, the card played, from the
     * room's entry), then the selection on the hand once they have played,
     * as one later in the fight. It came up at once on the grid's screen,
     * over the fight as it stood after its start. */
    const std::string& select = d["kind"].str();
    const std::string& room = d["context"]["room_type"].str();
    if (d["decision"].str() == "card_select" && (select == "hand" || select == "hand_upgrade") &&
        (room == "Monster" || room == "Elite" || room == "Boss") && !combat_ && !room_ && d["fight"].is_object() &&
        d["steps"].size() > 0 && decision_["decision"].str() != "combat_play") {
        Json fight = d["fight"];
        fight.set("steps", d["steps"]);
        show(fight);
        --decisions_; /* not a decision of the logic's */
        finishing_ = d;
        return;
    }
    CueLedger::seen(d["steps"]);
    /* the client's own purchases flew as it made them (ShopScreen::
     * purchased); a used card removal shows in the rebuilt shop */
    for (size_t i = 0; i < d["steps"].size(); ++i)
        for (size_t k = 0; k < d["steps"][i].size(); ++k) {
            const Json& c = d["steps"][i][k];
            if (c["t"].str() == "merchant_purchase" && (!c["auto"].b() || c["kind"].str() == "removal")) CueLedger::used(c);
        }
    close_ftue();
    /* The deck's changes (NRun.GlobalUi's previews) play over whatever
     * screen comes next. */
    if (!deck_previews_) deck_previews_ = new DeckPreviews(lib_);
    Node* previews = deck_previews_->layer();
    if (!previews->parent) tree_->root()->add_child(previews);
    deck_previews_->play(d["steps"], d["player"]["character"].str());
    play_global_cues(lib_, previews, d["steps"]);
    phase("cues");
    /* NSimpleCardsViewScreen.ShowScreen (Pandora's Box): a capstone over
     * whatever comes next; Trial's Double Down: NAbandonRunConfirmPopup
     * (NModalContainer) over the event */
    for (size_t i = 0; i < d["steps"].size(); ++i)
        for (size_t k = 0; k < d["steps"][i].size(); ++k) {
            const Json& c = d["steps"][i][k];
            if (c["call"].str() == "NAbandonRunConfirmPopup.Create") {
                CueLedger::used(c);
                open_confirm();
                continue;
            }
            if (c["t"].str() != "cards_view") continue;
            CueLedger::used(c);
            Json msg;
            msg.set("type", Json::make_string("pile"));
            msg.set("pile", Json::make_string("simple"));
            msg.set("cards", c["cards"]);
            msg.set("info", c["info"]);
            open_piles(msg);
            piles_button_ = 0;
        }
    std::string prev_kind = decision_["decision"].str();
    std::string prev_event = decision_["event_id"].str();
    std::string prev_stage = decision_["stage"].str();
    Json prev_player = decision_["player"];
    const std::string& kind = d["decision"].str();
    if (!shop_auto_ && auto_shop(d)) {
        /* LordsParasol.PurchaseEverything: the merchant's room as entered
         * (its shop_entry cue) or as the last decision left it buys by
         * itself, its input blocked; then the decision it led to (the card
         * removal's selection, ...) over the room */
        const Json* entry = cue_of(d, "shop_entry");
        Json shop = entry ? (*entry)["shop"] : last_shop_;
        if (shop.is_object()) {
            if (entry) CueLedger::used(*entry);
            else shop.set("player", prev_player);
            shop.set("steps", Json::make_array());
            shop_auto_ = true;
            auto_steps_ = d["steps"];
            auto_player_ = shop["player"];
            show(shop);
            --decisions_; /* not a decision of the logic's */
            if (lib_->audio()) lib_->audio()->steps(d["steps"]);
            finishing_ = d;
            return;
        }
    }
    if (combat_ && prev_kind == "combat_play" && kind == "combat_play") {
        if (lib_->audio()) lib_->audio()->decision(d);
        phase("audio");
        potions_.detach();
        decision_ = d;
        choices_ = choices(d);
        ++decisions_;
        last_combat_ = d;
        target_ = -1;
        combat_->update_decision(d);
        phase("fight");
        /* HP and gold as before the steps (their cues move them); the
         * potions as now (PotionModel.RemoveBeforeUse empties a slot as the
         * potion is used, a new one drops in) */
        Json bar_player = prev_player;
        bar_player.set("potions", d["player"]["potions"]);
        /* the relics as now too: their counters and status */
        bar_player.set("relics", d["player"]["relics"]);
        /* the bar as it stands when this one's would be the same (most of
         * a fight's cards change nothing on it: a new one was a tenth of
         * the console's time for a card played); a save's indicator, a
         * full belt's shake need a new one */
        Json bar_state = d;
        bar_state.set("player", bar_player);
        Json made_from = top_bar_key(bar_state);
        Node* old_bar = screen_->get_node("TopBarLayer");
        /* HP and the relics' counters and status changed: set in place (a
         * relic counting the cards played changed it for most of them) */
        bool same = old_bar && (made_from == bar_made_from_ || refresh_top_bar(old_bar, made_from, bar_made_from_));
        if (!same || any_cue(d, "saved") || any_cue(d, "potion_full")) {
            if (old_bar) { screen_->remove_child(old_bar); delete old_bar; }
            Node* bar = make_top_bar(lib_, bar_state, false, prev_player);
            if (bar) screen_->add_child(bar);
            if (bar && has_cue(d, "potion_full")) top_bar_potions_full(bar);
        }
        bar_made_from_ = made_from;
        phase("top bar");
        potions_.attach(screen_, d["player"]);
        phase("potions");
        return;
    }
    if (combat_ && prev_kind == "combat_play" && (kind == "rewards" || kind == "game_over" || kind == "event_choice") &&
        d["steps"].size() > 0) {
        /* Keep the actual room through its killing blow, including deaths
         * caused by powers and orbs. Open the overlay after playback; an
         * event's fight (the Battleworn Dummy) then fades back to its
         * event (ResumePreviousRoom): its blow was cut by the fade. */
        if (kind != "game_over" && lib_->audio()) lib_->audio()->expect(d);
        combat_->update_decision(d, true);
        finishing_ = d;
        fade_after_finishing_ = kind == "event_choice" && d["context"]["room_type"].str() == "Event";
        return;
    }
    if (ported_ && prev_kind == "event_choice" && decision_["layout"].str() == "Combat" && d["steps"].size() > 0 &&
        kind != "event_choice" && kind != "combat_play") {
        /* The event's room plays what the choice did (The Architect's last
         * exchange), then the screen after it. */
        ((EventScreen*)ported_)->play_room_steps(d["steps"], kind == "game_over");
        event_finishing_ = true;
        finishing_ = d;
        return;
    }
    if (combat_ && prev_kind == "combat_play" && kind == "card_select" && d["steps"].size() > 0) {
        /* toward the fight the selection is made in: its draws find their
         * cards in its hand (without it they found none, and the hand to
         * choose from lacked them: Dagger Throw's discard before its draw,
         * Tools of the Trade's discard at a turn's start from an empty hand,
         * stuck: GitHub #4) */
        combat_->play_steps(d["steps"], d["fight"].is_object() ? d["fight"] : Json());
        finishing_ = d;
        return;
    }
    if (lib_->audio()) {
        /* the room's music with the room (its banks parsed now); the run's
         * end at once */
        if (kind == "game_over" || (room_showing() && held_audio_.is_null())) {
            lib_->audio()->decision(d);
            held_audio_ = Json();
        } else {
            lib_->audio()->prepare(d);
            lib_->audio()->hold(d);
            held_audio_ = d;
        }
        if (kind != "combat_play") play_step_sounds(d["steps"]);
        if (kind == "map_select" && prev_kind != "map_select") lib_->audio()->ui("event:/sfx/ui/map/map_open");
    }
    potions_.detach();
    /* NOverlayStack keeps the run's top bar as the rewards' screens follow
     * each other: a potion's flight into its slot and its flash went with
     * the bar when the next reward was taken quickly (set3). The bar goes
     * on when only its HP, relic counters, gold or deck count changed. */
    Node* carried_bar = NULL;
    if ((prev_kind == "rewards" || prev_kind == "card_reward") && (kind == "rewards" || kind == "card_reward") &&
        screen_ && d["player"].is_object()) {
        Node* old_bar = screen_->get_node("TopBarLayer");
        if (old_bar && carry_top_bar(old_bar, top_bar_key(d), top_bar_key(decision_))) {
            screen_->remove_child(old_bar);
            carried_bar = old_bar;
        }
    }
    /* NOverlayStack keeps the current combat room behind rewards and
     * selections. Detach it before deleting the old overlay, then reparent
     * that same room into the next screen. */
    CombatScreen* kept_room = NULL;
    bool event_room = prev_kind == "event_choice" && decision_["layout"].str() == "Combat" && ported_ &&
        ((kind == "event_choice" && d["event_id"].str() == decision_["event_id"].str()) ||
         (kind == "combat_play" && d["view"]["encounter"] == decision_["combat_visuals"]["view"]["encounter"]));
    if (event_room) kept_room = ((EventScreen*)ported_)->take_combat();
    /* The Architect's end: the game over over the event's room as its last
     * steps left it (the player fallen); the event built again from its
     * last page stood the player back up beside its Proceed */
    bool keep_event = kind == "game_over" && prev_kind == "event_choice" && decision_["layout"].str() == "Combat" &&
                      ported_ && screen_;
    const std::string& room_type = d["context"]["room_type"].str();
    bool in_fight = room_type == "Monster" || room_type == "Elite" || room_type == "Boss";
    /* the last fight's state is for its own aftermath only: the next fight's
     * first selection (Gambling Chip) must not show the old hand */
    if (!in_fight) last_combat_ = Json();
    bool combat_screen = kind == "combat_play" || kind == "card_select" || kind == "rewards" || kind == "card_reward";
    if (((in_fight && combat_screen) || kind == "game_over") && (combat_ || room_)) {
        kept_room = combat_ ? combat_ : room_;
        Node* room_node = kept_room->root_node();
        if (room_node && room_node->parent) room_node->parent->remove_child(room_node);
        if (screen_ == room_node) screen_ = NULL;
        if (kept_room == combat_) combat_ = NULL;
        if (kept_room == room_) room_ = NULL;
        Node* bar = room_node ? room_node->get_node("TopBarLayer") : NULL;
        if (bar) { room_node->remove_child(bar); delete bar; }
    }
    /* A selection from the hand ends with its decision */
    if (kept_room) kept_room->end_hand_select();
    if (prev_kind == "rewards" && ported_) reward_focus_ = ((RewardsScreen*)ported_)->focused();
    if (prev_kind == "shop" && ported_) {
        ShopScreen* shop = (ShopScreen*)ported_;
        shop_open_ = shop->inventory_open();
        shop_kind_ = shop->focused_kind();
        shop_index_ = shop->focused_index();
        shop_hand_ = shop->hand_state(&shop_hand_pos_, &shop_hand_t_);
    }
    /* the same room's next decision: its screen's loops carry on */
    loops_.clear();
    drop_held_particles();
    {
        const Json& now = d["context"];
        const Json& was = decision_["context"];
        if (screen_ && !decision_.is_null() && now["floor"].i(-1) == was["floor"].i(-2) && now["act"] == was["act"] &&
            now["room_type"] == was["room_type"])
            collect_loops(screen_, anim_path("", screen_, 0));
    }
    decision_ = d;
    choices_ = choices(d);
    focus_ = 0;
    ++decisions_;
    phase("loops");
    RunScreen* kept_event = NULL;
    Node* kept_event_node = NULL;
    if (keep_event) {
        kept_event = ported_;
        kept_event_node = screen_;
        ported_ = NULL;
        screen_ = NULL;
        if (kept_event_node->parent) kept_event_node->parent->remove_child(kept_event_node);
        Node* bar = kept_event_node->get_node("TopBarLayer");
        if (bar) {
            kept_event_node->remove_child(bar);
            delete bar;
        }
    }
    if (screen_) {
        screen_->parent->remove_child(screen_);
        delete screen_;
        screen_ = NULL;
    }
    delete combat_;
    combat_ = NULL;
    delete ported_;
    ported_ = NULL;
    delete room_;
    room_ = kept_room;
    delete behind_;
    behind_ = NULL;
    phase("old screen");
    target_ = -1;
    std::string err;
    if (kind == "rewards") {
        /* Over the room; a new rewards screen continues the last one (a
         * reward taken) without its slide-in; back from the card reward
         * screen it slides in again (AfterOverlayShown). */
        RewardsScreen* s = new RewardsScreen(lib_);
        if (d["crystal_sphere"].is_object() && prev_kind == "crystal_sphere") {
            /* Just after the last divination: what it revealed, and the
             * rewards 0.75 s later (CompleteMinigame's Cmd.Wait). */
            s->set_delay(0.75);
            s->set_background(crystal_sphere_behind(d["crystal_sphere"], last_crystal_));
        } else {
            s->set_background(overlay_background(d, true));
        }
        bool again = prev_kind == "rewards" || prev_kind == "card_reward";
        s->set_continuing(prev_kind != "rewards", again ? reward_focus_ : 0);
        s->set_fresh(!again);
        ported_ = s;
        screen_ = s->build(d, &err);
        if (!screen_) {
            log_warn("rewards screen: %s", err.c_str());
            delete ported_;
            ported_ = NULL;
        }
    }
    if (kind == "card_reward") {
        /* Over the room (the fight's or the event's). */
        CardRewardScreen* s = new CardRewardScreen(lib_);
        s->set_background(overlay_background(d, true));
        ported_ = s;
        screen_ = s->build(d, &err);
        if (!screen_) {
            log_warn("card reward screen: %s", err.c_str());
            delete ported_;
            ported_ = NULL;
        }
    }
    const std::string& select_kind = d["kind"].str();
    if (kind == "card_select" && room_ && (select_kind == "hand" || select_kind == "hand_upgrade")) {
        /* NPlayerHand.SelectCards: on the fight itself */
        ported_ = new HandSelectScreen(room_);
        screen_ = ported_->build(d, &err);
    } else if (kind == "card_select") {
        /* In a fight, over the fight (as it is); at the rest site or the
         * shop, over the room. */
        const std::string& rt = d["context"]["room_type"].str();
        bool in_fight = rt == "Monster" || rt == "Elite" || rt == "Boss";
        CardSelectScreen* s = new CardSelectScreen(lib_);
        s->set_background(in_fight || rt == "RestSite" || rt == "Shop" ? overlay_background(d, false) : NULL);
        ported_ = s;
        screen_ = s->build(d, &err);
        if (!screen_) {
            log_warn("card select screen: %s", err.c_str());
            delete ported_;
            ported_ = NULL;
        }
    }
    if (kind == "bundle_select") {
        /* Over the event's room. */
        BundleSelectScreen* s = new BundleSelectScreen(lib_);
        s->set_background(overlay_background(d, false));
        ported_ = s;
        screen_ = s->build(d, &err);
        if (!screen_) {
            log_warn("bundle select screen: %s", err.c_str());
            delete ported_;
            ported_ = NULL;
        }
    }
    if (kind == "event_choice") collect_room_cues(d);
    else if (kind == "map_select") {
        room_vfx_.clear();
        room_vfx_event_.clear();
        event_portrait_ = Json();
    }
    if (kind == "event_choice") {
        /* the same room's next page, after a card selection over it too
         * (Neow's relic): the ancient's banner stays settled, as the game's
         * room does under the overlay (it played its entrance again, rp116) */
        bool same_room = !last_event_.is_null() && !d["event_id"].str().empty() &&
                         last_event_["event_id"].str() == d["event_id"].str() &&
                         last_event_["context"]["total_floor"].i() == d["context"]["total_floor"].i();
        last_event_ = d;
        EventScreen* event = new EventScreen(lib_);
        event->set_room_portrait(event_portrait_);
        event->set_continued((prev_kind == "event_choice" && !prev_event.empty() && prev_event == d["event_id"].str()) || same_room);
        if (!room_showing()) event->hold_entry_sfx();
        if (event_room) { event->set_combat(room_); room_ = NULL; }
        ported_ = event;
        screen_ = ported_->build(d, &err);
        if (!screen_) {
            log_warn("event screen: %s", err.c_str());
            delete ported_;
            ported_ = NULL;
        }
    }
    if (kind == "rest_site") {
        /* Just chosen (from the room, or after the smith's selection): the
         * choices fade out and the fire goes out. */
        RestSiteScreen* s = new RestSiteScreen(lib_);
        if ((prev_kind == "rest_site" || prev_kind == "card_select") && last_rest_["options"].size() > 0)
            s->set_after_choice(last_rest_);
        last_rest_ = d;
        ported_ = s;
        screen_ = s->build(d, &err);
        if (!screen_) {
            log_warn("rest site screen: %s", err.c_str());
            delete ported_;
            ported_ = NULL;
        }
    }
    if (kind == "treasure") {
        /* The change from the stage before (closed -> open -> done) is
         * animated. */
        TreasureScreen* s = new TreasureScreen(lib_);
        if (prev_kind == "treasure") s->set_previous_stage(prev_stage);
        ported_ = s;
        screen_ = s->build(d, &err);
        if (!screen_) {
            log_warn("treasure screen: %s", err.c_str());
            delete ported_;
            ported_ = NULL;
        }
    }
    if (kind == "crystal_sphere") {
        CrystalSphereScreen* s = new CrystalSphereScreen(lib_);
        if (prev_kind == "crystal_sphere") s->set_previous(last_crystal_);
        last_crystal_ = d;
        ported_ = s;
        screen_ = s->build(d, &err);
        if (!screen_) {
            log_warn("crystal sphere screen: %s", err.c_str());
            delete ported_;
            ported_ = NULL;
        }
    }
    if (kind == "map_select") {
        ported_ = new MapScreen(lib_);
        ((MapScreen*)ported_)->set_map_ftue_seen(!ftue_pending("map_select_ftue"));
        screen_ = ported_->build(d, &err);
        if (!screen_) {
            log_warn("map screen: %s", err.c_str());
            delete ported_;
            ported_ = NULL;
        }
    }
    if (kind == "shop") {
        last_shop_ = d;
        /* After a purchase (or the card removal's selection) the inventory
         * stays open where it was. */
        ShopScreen* s = new ShopScreen(lib_);
        bool again = prev_kind == "shop" || prev_kind == "card_select";
        s->set_state(again && shop_open_, shop_kind_, shop_index_);
        s->set_again(again);
        if (again && shop_open_ && shop_hand_) s->set_hand_state(shop_hand_pos_, shop_hand_t_);
        if (shop_auto_) s->set_auto(auto_steps_);
        ported_ = s;
        screen_ = s->build(d, &err);
        if (!screen_) {
            log_warn("shop screen: %s", err.c_str());
            delete ported_;
            ported_ = NULL;
        }
    }
    if (kind == "game_over") {
        GameOverScreen* s = new GameOverScreen(lib_);
        if (kept_event) behind_ = kept_event; /* its nodes go with the screen's */
        s->set_background(kept_event_node ? kept_event_node : overlay_background(d, true));
        ported_ = s;
        screen_ = s->build(d, &err);
        if (!screen_) {
            log_warn("game over screen: %s", err.c_str());
            delete ported_;
            ported_ = NULL;
        }
    }
    if (kind == "combat_play") {
        bool continuing = room_ != NULL;
        if (prev_kind != "combat_play" && !continuing) enemy_places_.clear(); /* a new fight */
        /* NPlayerHand, its _lastFocusedHolderIdx with it, is the fight's: a
         * new fight's first hand focuses the first card drawn
         * (NCombatRoom.DefaultFocusedControl is the empty hand's
         * CardHolderContainer, and AddCardHolder gives the first holder added
         * to it the focus). The last fight's index, kept, put it anywhere. */
        int floor = d["context"]["total_floor"].i(-1);
        if (floor != hand_focus_floor_) {
            hand_focus_floor_ = floor;
            hand_focus_ = 0;
        }
        Json before = prev_kind == "combat_play" ? last_combat_ : Json();
        /* each turn the same: CombatManager.StartTurn enables the hand
         * (AnimEnable) before its draw, and an empty hand's container gives
         * the first card drawn the focus; a card kept from the turn before
         * keeps it (focus_through_turn). The index kept from the last turn's
         * moves put it anywhere, mid-draw over a reshuffle too. */
        int turn_focus = focus_through_turn(before, d, hand_focus_);
        if (turn_focus != -2) hand_focus_ = turn_focus < 0 ? 0 : turn_focus;
        last_combat_ = d;
        if (continuing) {
            combat_ = room_;
            room_ = NULL;
            screen_ = combat_->root_node();
            combat_->set_hand_focus(hand_focus_);
            combat_->update_decision(d);
            if (event_room) combat_->show_start_banner();
        } else {
            combat_ = new CombatScreen(lib_);
            combat_->set_hand_focus(hand_focus_);
            combat_->set_layout_memory(&enemy_places_);
            combat_->set_previous(before);
            screen_ = combat_->build(prev_kind == "combat_play" ? d : CombatScreen::before_steps(d), &err);
        }
        if (combat_ && ftue_pending("shuffle_ftue")) combat_->watch_shuffle(true);
        if (!screen_) {
            log_warn("combat screen: %s", err.c_str());
            delete combat_;
            combat_ = NULL;
        } else if (!continuing && prev_kind == "combat_play") {
            /* What the last command did: the cards' effects, the enemies'
             * turn. */
            combat_->play_steps(d["steps"]);
        } else if (!continuing) {
            /* CombatManager.StartCombat: the first turn's start (its waits,
             * energy, draws, relics) plays from the room's entry; the combat
             * rules FTUE first, its close the start banner */
            combat_->hide_revealed_intents(d["steps"]);
            combat_->play_steps(d["steps"], d);
            if (ftue_pending("combat_rules_ftue")) combat_rules_wait_ = true;
            else combat_->show_start_banner();
        }
    }
    plain_ = !screen_;
    if (!screen_) screen_ = plain_screen(d);
    phase(kind.c_str());
    /* The top bar over every screen of the run. */
    bar_made_from_ = Json();
    if (d["player"].is_object() && kind != "game_over") {
        Node* bar = carried_bar ? carried_bar : make_top_bar(lib_, d, d["context"]["room_type"].str() == "Map", prev_player);
        carried_bar = NULL;
        if (bar) screen_->add_child(bar);
        /* Player.AddPotionFailed: NPotionContainer.PlayAddFailedAnim */
        if (bar && has_cue(d, "potion_full")) top_bar_potions_full(bar);
    }
    phase("top bar");
    /* The room's screen shake target, unless a fight's room holds it. */
    if (ported_ && ported_->shake_target() && !ScreenShake::get().target())
        screen_->add_child(make_shake_driver(ported_->shake_target()));
    /* What the choice did outside a fight (the fights play their own): the
     * rewards after one too, which no fight plays (Lucky Fysh's flash as a
     * card was taken). */
    bool fight_plays = in_fight && (kind == "combat_play" || kind == "card_select");
    if (!fight_plays && kind != "game_over") play_room_cues(lib_, screen_, d);
    /* NEventRoom's own effects (OnRoomEnter) stay for all its pages. */
    if (kind == "event_choice")
        for (size_t i = 0; i < room_vfx_.size(); ++i) add_room_vfx(lib_, screen_, room_vfx_[i]);
    potions_.attach(screen_, d["player"]);
    phase("room cues, potions");
    if (!loops_.empty()) restore_loops(screen_, anim_path("", screen_, 0));
    loops_.clear();
    drop_held_particles();
    phase("loops");
    tree_->root()->add_child(screen_);
    if (deck_previews_) {
        Node* previews = deck_previews_->layer();
        tree_->root()->remove_child(previews);
        tree_->root()->add_child(previews);
    }
    if (transition_ && transition_->parent) {
        tree_->root()->remove_child(transition_); tree_->root()->add_child(transition_);
    }
    refresh_plain_screen();
}

void GameClient::drop_held_particles() {
    for (std::map<std::string, Particles2D*>::iterator i = held_particles_.begin(); i != held_particles_.end(); ++i)
        delete i->second;
    held_particles_.clear();
}

/* A room's screen is rebuilt for each of its decisions (a purchase, an
 * event's next page, a rest site's choice) where the game keeps its nodes:
 * what loops in it (Spine tracks, AnimationPlayers, particle emitters)
 * carries on from where it was instead of starting over, by node path. */
static std::string anim_path(const std::string& parent, Node* n, size_t index) {
    /* from a room's scene root (NMerchantRoom, NRestSiteRoom, an event
     * layout...) on: the same room drawn behind an overlay matches too */
    const std::string& s = n->script;
    if ((s.size() > 7 && s.compare(s.size() - 7, 7, "Room.cs") == 0) || (s.size() > 9 && s.compare(s.size() - 9, 9, "Layout.cs") == 0))
        return "@" + s;
    return parent + "/" + n->name + format("#%d", (int)index);
}

void GameClient::collect_loops(Node* n, const std::string& path) {
    if (n->type == "SpineSprite") {
        SpAnimationState* st = ((SpineSprite*)n)->animation_state();
        for (int t = 0; st && t < 4; ++t)
            if (st->current(t) && st->current_loop(t))
                loops_[format("%s@%d", path.c_str(), t)] = std::make_pair(st->current(t)->name, (double)st->track_time(t));
    } else if (n->type == "AnimationPlayer") {
        std::string a = ((AnimationPlayer*)n)->looping();
        if (!a.empty()) loops_[path] = std::make_pair(a, ((AnimationPlayer*)n)->position());
    } else if (n->type == "GPUParticles2D" || n->type == "CPUParticles2D") {
        Particles2D* p = (Particles2D*)n;
        if (p->emitting && !p->one_shot) {
            loops_[path] = std::make_pair(std::string("particles"), p->clock());
            std::map<std::string, Particles2D*>::iterator h = held_particles_.find(path);
            if (h != held_particles_.end()) delete h->second;
            held_particles_[path] = Particles2D::take(*p);
        }
    }
    for (size_t i = 0; i < n->children.size(); ++i) collect_loops(n->children[i], anim_path(path, n->children[i], i));
}

void GameClient::restore_loops(Node* n, const std::string& path) {
    if (n->type == "SpineSprite") {
        SpAnimationState* st = ((SpineSprite*)n)->animation_state();
        for (int t = 0; st && t < 4; ++t) {
            std::map<std::string, std::pair<std::string, double> >::const_iterator it = loops_.find(format("%s@%d", path.c_str(), t));
            if (it != loops_.end() && st->current(t) && st->current_loop(t) && st->current(t)->name == it->second.first)
                st->set_track_time(t, (float)it->second.second);
        }
    } else if (n->type == "AnimationPlayer") {
        std::map<std::string, std::pair<std::string, double> >::const_iterator it = loops_.find(path);
        if (it != loops_.end()) ((AnimationPlayer*)n)->resume(it->second.first, it->second.second);
    } else if (n->type == "GPUParticles2D" || n->type == "CPUParticles2D") {
        /* the old emitter's particles carry on in the new one; one that
         * differs fills from empty, warmed up as long as the old one ran (a
         * lifetime at most), so it shows as full as it was */
        std::map<std::string, std::pair<std::string, double> >::const_iterator it = loops_.find(path);
        Particles2D* p = (Particles2D*)n;
        std::map<std::string, Particles2D*>::iterator h = held_particles_.find(path);
        if (h != held_particles_.end() && p->emitting && !p->one_shot && p->adopt(*h->second)) {
            /* adopted */
        } else if (it != loops_.end() && p->emitting && !p->one_shot) {
            double run = it->second.second, life = p->lifetime * (1.0 + p->lifetime_randomness);
            if (run > p->preprocess) p->preprocess = run < life ? run : life;
        }
    }
    for (size_t i = 0; i < n->children.size(); ++i) restore_loops(n->children[i], anim_path(path, n->children[i], i));
}

/* An event's own effects (OnRoomEnter's) and its portrait as a page set
 * it: NEventRoom keeps them for the event's later pages. */
void GameClient::collect_room_cues(const Json& d) {
    if (d["event_id"].str() != room_vfx_event_) {
        room_vfx_.clear();
        event_portrait_ = Json();
        room_vfx_event_ = d["event_id"].str();
    }
    const Json& steps = d["steps"];
    for (size_t i = 0; i < steps.size(); ++i)
        for (size_t k = 0; k < steps[i].size(); ++k) {
            const Json& c = steps[i][k];
            const std::string& call = c["call"].str();
            if (c["t"].str() == "event_portrait") {
                event_portrait_ = c;
                CueLedger::used(c);
            } else if (c["t"].str() == "ui" && (call == "NMirrorVfx.Create" || call == "NRainVfx.Create")) {
                CueLedger::used(c);
                if (std::find(room_vfx_.begin(), room_vfx_.end(), call) == room_vfx_.end()) room_vfx_.push_back(call);
            }
        }
}

void GameClient::clear_screen() {
    if (lib_->audio()) lib_->audio()->menu();
    close_pause();
    quitting_ = false;
    if (transition_) { transition_->phase = 0; transition_->visible = false; }
    transition_pending_ = Json();
    potions_.detach();
    if (deck_previews_) deck_previews_->clear();
    if (screen_) {
        if (screen_->parent) screen_->parent->remove_child(screen_);
        delete screen_;
        screen_ = NULL;
    }
    delete combat_;
    combat_ = NULL;
    delete ported_;
    ported_ = NULL;
    delete room_;
    room_ = NULL;
    delete behind_;
    behind_ = NULL;
    decision_ = Json();
    choices_.clear();
    menu_requested_ = false;
    last_combat_ = Json();
    last_event_ = Json();
    last_rest_ = Json();
    last_shop_ = Json();
    finishing_ = Json();
    event_finishing_ = false;
    fade_after_finishing_ = false;
    reward_press_ = false;
    enemy_places_.clear();
}

void GameClient::pick(size_t i) {
    if (i >= choices_.size()) return;
    send(choices_[i].command);
}

/* Like tools/random_runs.py: mostly play cards, then end the turn. */
void GameClient::choose_automatically() {
    if (script_at_ < script_.size()) {
        send(script_[script_at_++]);
        return;
    }
    if (decision_["decision"].str() == "card_select") {
        int available = (int)decision_["cards"].size();
        int count = decision_["min_select"].i(1);
        if (count < 0) count = 0;
        if (count > available) count = available;
        if (count == 0) { send(action("skip_select")); return; }
        std::vector<int> indices;
        for (int i = 0; i < available; ++i) indices.push_back(i);
        std::string selected;
        for (int i = 0; i < count; ++i) {
            size_t pick = next_rand() % indices.size();
            int index = indices[pick];
            selected += format(i ? ",%d" : "%d", decision_["cards"][(size_t)index]["index"].i(index));
            indices.erase(indices.begin() + (long)pick);
        }
        send(action("select_cards", "\"indices\":" + quoted(selected)));
        return;
    }
    if (game_over()) {
        /* The game over screen's buttons as soon as each is enabled. */
        PadState a;
        a.pressed = a.held = PadState::A;
        handle_input(a);
        return;
    }
    if (choices_.empty()) return;
    size_t n = choices_.size();
    if (decision_["decision"].str() == "combat_play" && n > 1 && next_rand() % 10 != 0) n -= 1; /* not "End turn" */
    pick(next_rand() % n);
}

/* Combat with a pad, as the game plays it (NPlayerHand, NControllerCardPlay):
 * the hand has the focus (left / right); A takes the focused card to the
 * centre: a single-enemy card aims at an enemy (the last one aimed at, else
 * the first; left / right change it), other cards show what they hit; A
 * again plays it, B puts it back. Y ends the turn. */
void GameClient::combat_input(const PadState& pad) {
    static const Json none;
    const Json& enemies = decision_["enemies"];
    int n = combat_->hand_size();
    int ne = (int)enemies.size();
    int focus = combat_->focused_card();
    if (combat_->playing()) {
        const Json* played = hand_card(focus);
        if (!played) {
            combat_->end_play();
            target_ = -1;
            return;
        }
        const Json& card = *played;
        bool single = card["target_type"].str() == "AnyEnemy";
        if (single && ne > 0 && (pad.pressed & (PadState::LEFT | PadState::RIGHT))) {
            /* Focus moves between the targets' hitboxes (no wrap). */
            int step = (pad.pressed & PadState::LEFT) ? -1 : 1;
            for (int t = target_ + step; t >= 0 && t < ne; t += step)
                if (combat_->set_play_target(t)) {
                    target_ = t;
                    break;
                }
        }
        if (pad.pressed & PadState::B) {
            combat_->end_play();
            target_ = -1;
        } else if (pad.pressed & PadState::A) {
            /* NCardPlay.TryPlayCard: LastTargetedCreature. */
            const std::string& type = card["target_type"].str();
            if (single) last_target_ = enemies[(size_t)target_]["combat_id"].i(-1);
            else if (type == "AllEnemies" || type == "AllAllies") last_target_ = -1;
            std::string cmd = single ? action("play_card", format("\"card_index\":%d,\"target_index\":%d", card["index"].i(),
                                                                  enemies[(size_t)target_]["index"].i()))
                                     : action("play_card", format("\"card_index\":%d", card["index"].i()));
            combat_->commit_play(combat_->busy());
            target_ = -1;
            send(cmd);
            /* AutoDisableCannotPlayCardFtueCheck: eight cards played */
            if (++ftue_cards_played_ == 8 && ftue_pending("cannot_play_card_ftue")) ftue_seen("cannot_play_card_ftue");
        }
        return;
    }
    if (combat_->creatures_focused()) {
        /* NCreature hitboxes: left / right between them, down or B back;
         * the end turn button still answers */
        if (pad.pressed & (PadState::LEFT | PadState::RIGHT)) {
            combat_->move_creature_focus((pad.pressed & PadState::LEFT) ? -1 : 1);
            return;
        }
        if (pad.pressed & (PadState::DOWN | PadState::B)) {
            combat_->unfocus_creatures();
            return;
        }
        if (pad.pressed & (PadState::A | PadState::UP)) return;
    }
    if (pad.pressed & PadState::UP) {
        /* CardHolderContainer.FocusNeighborTop: the creatures */
        combat_->focus_creatures();
        return;
    }
    if (n > 0 && focus >= 0 && (pad.pressed & (PadState::LEFT | PadState::RIGHT))) {
        focus = combat_->next_hand_card(focus, (pad.pressed & PadState::LEFT) ? -1 : 1);
        hand_focus_ = focus;
        combat_->set_hand_focus(focus);
    }
    if ((pad.pressed & PadState::A) && focus >= 0 && focus < n) {
        const Json* in_hand = hand_card(focus);
        const Json& card = in_hand ? *in_hand : none;
        /* NControllerCardPlay.Start: card_select.mp3; an unplayable card
         * stays in the hand (NCardPlay.CannotPlayThisCardFtueCheck: too
         * costly, the FTUE) and the player says why (1 s). */
        if (lib_->audio()) lib_->audio()->ui("card_select.mp3");
        /* can_play is CardModel.CanPlay (the energy and stars included):
         * an X card's cost is the X it was last played for
         * (CardEnergyCost.GetResolved), more than the energy after an
         * Energy Potion's turn, and Skewer could not be chosen (rp111) */
        if (!card["can_play"].b()) {
            if (card["unplayable_reason"].str() == "EnergyCostTooHigh" && ftue_pending("cannot_play_card_ftue"))
                open_ftue("cannot_play_card_ftue", std::vector<CanvasItem*>(1, screen_item("EndTurnButton")));
            if (card["unplayable_line"].is_string()) combat_->think(card["unplayable_line"].str(), 1.0);
            return;
        }
        const std::string& type = card["target_type"].str();
        if (type == "AnyEnemy") {
            if (ne == 0) return;
            target_ = 0;
            for (int i = 0; i < ne; ++i)
                if (enemies[(size_t)i]["combat_id"].i(-2) == last_target_) target_ = i;
        } else if (type == "AnyAlly") {
            return; /* no other player to aim at */
        } else {
            target_ = -1;
        }
        combat_->begin_play(focus, type, target_);
        if (type == "AnyEnemy" && !combat_->set_play_target(target_)) {
            /* Not shown (its scene failed to load): the first that is. */
            for (int t = 0; t < ne; ++t)
                if (combat_->set_play_target(t)) {
                    target_ = t;
                    break;
                }
        }
    } else if (client_settings()["long_press"].b()) {
        /* Long press confirmation: Y held until the bar fills */
        combat_->hold_end_turn((pad.pressed & PadState::Y) != 0, (pad.held & PadState::Y) != 0);
    } else if (pad.pressed & PadState::Y) {
        if (!ftue_instead(action("end_turn"))) send(action("end_turn"));
    }
}

/* NTopBarPauseButton (the pause hotkey): the pause menu over the run, in
 * NCapstoneContainer. Screens where Start means back keep it. */
/* NCapstoneContainer: the run's overlays (pause menu, settings, the
 * compendium, the pile and map views) are in a canvas layer over the room,
 * so nothing of it (a raised hand card, its tips) draws over them */
void GameClient::add_capstone(Node* n) {
    if (!n) return;
    if (n->is_canvas_item()) ((CanvasItem*)n)->z_index = 100;
    tree_->root()->add_child(n);
}

void GameClient::open_pause() {
    std::string err;
    pause_ = new PauseMenu(lib_);
    pause_node_ = pause_->build(!game_over(), &err);
    if (!pause_node_) {
        log_warn("pause menu: %s", err.c_str());
        delete pause_;
        pause_ = NULL;
        return;
    }
    /* NTopBarPauseButton's hotkey (NButton's ui_click),
     * NCapstoneSubmenuStack.ShowScreen. */
    if (lib_->audio()) {
        lib_->audio()->ui("event:/sfx/ui/clicks/ui_click");
        lib_->audio()->ui("event:/sfx/ui/pause_open");
    }
    add_capstone(pause_node_);
}

void GameClient::open_confirm() {
    if (confirm_) return;
    std::string err;
    confirm_ = new ConfirmPopup(lib_);
    confirm_node_ = confirm_->build(&err);
    if (confirm_node_) add_capstone(confirm_node_);
    else {
        log_warn("abandon popup: %s", err.c_str());
        delete confirm_;
        confirm_ = NULL;
    }
}

void GameClient::close_confirm() {
    if (confirm_node_) {
        if (confirm_node_->parent) confirm_node_->parent->remove_child(confirm_node_);
        delete confirm_node_;
        confirm_node_ = NULL;
    }
    delete confirm_;
    confirm_ = NULL;
}

void GameClient::close_pause() {
    close_confirm();
    if (pause_node_) {
        if (pause_node_->parent) pause_node_->parent->remove_child(pause_node_);
        delete pause_node_;
        pause_node_ = NULL;
    }
    delete pause_;
    pause_ = NULL;
}

/* The pause menu's input while it is open; true when it took the pad. */
bool GameClient::pause_input(const PadState& pad) {
    if (settings_input(pad)) return true;
    if (confirm_) {
        /* NAbandonRunConfirmPopup (the pause menu's Give Up, Trial's Double
         * Down): Confirm gives up (RunManager.Abandon), Cancel closes it. */
        ConfirmPopup::Action a = confirm_->input(pad);
        if (a == ConfirmPopup::YES) {
            close_pause();
            send("{\"cmd\":\"give_up\"}");
        } else if (a == ConfirmPopup::NO) {
            close_confirm();
        }
        return true;
    }
    if (!pause_) return false;
    PauseMenu::Action a = pause_->input(pad);
    if (a == PauseMenu::RESUME) {
        if (lib_->audio()) lib_->audio()->ui("event:/sfx/ui/pause_close");
        close_pause();
    } else if (a == PauseMenu::GIVE_UP) {
        open_confirm();
    } else if (a == PauseMenu::SETTINGS) {
        std::string err;
        settings_screen_ = new SettingsScreen(lib_);
        Json s = settings_;
        s.set("in_run", Json::make_bool(true));
        settings_node_ = settings_screen_->build(s, &err);
        if (settings_node_) add_capstone(settings_node_);
        else {
            log_warn("settings: %s", err.c_str());
            delete settings_screen_;
            settings_screen_ = NULL;
        }
    } else if (a == PauseMenu::COMPENDIUM) {
        std::string err;
        compendium_ = new CompendiumScreen(lib_);
        compendium_node_ = compendium_->build(lower(decision_["player"]["character"].str()), &err);
        if (compendium_node_) {
            add_capstone(compendium_node_);
            send_query(CompendiumScreen::first_query());
        } else {
            log_warn("compendium: %s", err.c_str());
            delete compendium_;
            compendium_ = NULL;
        }
    } else if (a == PauseMenu::SAVE_AND_QUIT) {
        /* NPauseMenu.CloseToMenu: the run was saved as its room was
         * entered; the logic lets it go and answers with the menu. */
        close_pause();
        if (lib_->audio()) lib_->audio()->menu();
        quitting_ = true;
        send("{\"cmd\":\"return_to_menu\"}");
    }
    return true;
}

/* ---- the settings ---- */

/* Asked of the logic past the command queue (an answer of its own type,
 * no decision waits on it). */
void GameClient::request_settings() { send_query("{\"cmd\":\"settings\"}"); }

void GameClient::send_query(const std::string& command) {
    if (link_) link_->send(command);
}

void GameClient::apply_volumes(SceneLibrary* lib, float master, float bgm, float sfx, float ambience) {
    if (!lib || !lib->audio()) return;
    AudioEvents& e = lib->audio()->events();
    e.bus_volume("bus:/", master * master);
    e.bus_volume("bus:/Music", bgm * bgm);
    e.bus_volume("bus:/SFX", sfx * sfx);
    e.bus_volume("bus:/Ambience", ambience * ambience);
}

void GameClient::apply_settings(const Json& s) {
    settings_ = s;
    /* LocManager.SetLanguage: the logic's language is the client's */
    const std::string& lang = s["language"].str();
    if (!lang.empty() && lang != Loc::language()) {
        Loc::set_language(lang);
        ++language_version_;
    }
    set_client_settings(s);
    set_rtl_text_effects(s["text_effects"].b(true));
    if (combat_) combat_->refresh_hand_indices();
    ++settings_version_;
    apply_volumes(lib_, s["master"].f(0.5f), s["bgm"].f(0.5f), s["sfx"].f(0.5f), s["ambience"].f(0.5f));
    /* NScreenshakePaginator.GetShakeMultiplier */
    static const float shake[5] = { 0, 0.5f, 1, 2, 4 };
    int k = s["screenshake"].i(2);
    ScreenShake::get().set_multiplier(k >= 0 && k < 5 ? shake[k] : (float)k);
    if (settings_screen_) settings_screen_->set_settings(s);
    if (combat_) combat_->update_phobia_mode();
    if (room_) room_->update_phobia_mode();
}

/* NSettingsScreen over the run (the pause menu's Settings); true when it
 * took the pad. */
bool GameClient::settings_input(const PadState& pad) {
    if (compendium_) {
        /* the pause menu's Compendium */
        std::string cmd;
        CompendiumScreen::Action a = compendium_->input(pad, &cmd);
        if (!cmd.empty()) send_query(cmd);
        if (a == CompendiumScreen::BACK) {
            if (compendium_node_->parent) compendium_node_->parent->remove_child(compendium_node_);
            delete compendium_node_;
            compendium_node_ = NULL;
            delete compendium_;
            compendium_ = NULL;
        }
        return true;
    }
    if (!settings_screen_) return false;
    std::string cmd;
    SettingsScreen::Action a = settings_screen_->input(pad, &cmd);
    if (!cmd.empty() && link_) link_->send(cmd);
    if (a == SettingsScreen::BACK) {
        if (settings_node_) {
            if (settings_node_->parent) settings_node_->parent->remove_child(settings_node_);
            delete settings_node_;
            settings_node_ = NULL;
        }
        delete settings_screen_;
        settings_screen_ = NULL;
    }
    return true;
}

/* ---- the deck and pile screens ---- */

void GameClient::open_piles(const Json& msg) {
    close_piles();
    std::string err;
    piles_ = new PileScreen(lib_);
    piles_node_ = piles_->build(msg, &err);
    if (!piles_node_) {
        log_warn("pile screen: %s", err.c_str());
        delete piles_;
        piles_ = NULL;
        return;
    }
    add_capstone(piles_node_);
}

void GameClient::close_piles() {
    if (piles_node_) {
        if (piles_node_->parent) piles_node_->parent->remove_child(piles_node_);
        delete piles_node_;
        piles_node_ = NULL;
    }
    delete piles_;
    piles_ = NULL;
    delete map_view_;
    map_view_ = NULL;
}

void GameClient::open_map_view(const Json& msg) {
    close_piles();
    std::string err;
    map_view_ = new MapScreen(lib_);
    piles_node_ = map_view_->build(msg, &err);
    if (!piles_node_) {
        log_warn("map view: %s", err.c_str());
        delete map_view_;
        map_view_ = NULL;
        return;
    }
    add_capstone(piles_node_);
    /* NMerchantRoom: NMapScreen.Opened -> ToggleMerchantTrack */
    if (lib_->audio() && decision_["context"]["room_type"].str() == "Shop") lib_->audio()->merchant_map(true);
}

/* The pile screens' input while one is open, or the buttons that open
 * them: LB the deck (NTopBarDeckButton) on any run screen with the top
 * bar; LT, RT, RB the draw, discard and exhaust piles in combat
 * (NCombatPileButton). True when it took the pad. */
bool GameClient::piles_input(const PadState& pad) {
    if (piles_) {
        if (!piles_->input(pad, piles_button_)) {
            close_piles();
        }
        return true;
    }
    if (map_view_) {
        /* B is the drawing's while it or the tools have the pad */
        if ((pad.pressed & (PadState::B | PadState::BACK)) && !map_view_->drawing_active()) {
            if (lib_->audio()) lib_->audio()->ui("event:/sfx/ui/map/map_close");
            /* NMapScreen.Closed -> ToggleMerchantTrack */
            if (lib_->audio() && decision_["context"]["room_type"].str() == "Shop") lib_->audio()->merchant_map(false);
            close_piles();
        } else {
            map_view_->input(pad);
        }
        return true;
    }
    if (piles_asked_ || waiting_ || decision_.is_null() || game_over() || potions_.active()) return false;
    if (combat_ && (combat_->busy() || target_ >= 0)) return false;
    const std::string& kind = decision_["decision"].str();
    /* a card reward or a card selection (Quasar's choice in a fight): the
     * deck only, NTopBarDeckButton's hotkey over the screen (a pick wants
     * the deck in view); the map and the fight's piles are not */
    bool choosing = kind == "card_select" || kind == "card_reward";
    const char* pile = NULL;
    unsigned button = 0;
    /* the top bar's map and deck buttons' hotkeys: NButton's ui_click (the
     * combat piles, NCombatCardPile, play none) */
    if ((pad.pressed & PadState::BACK) && kind != "map_select" && !choosing) {
        if (lib_->audio()) {
            lib_->audio()->ui("event:/sfx/ui/clicks/ui_click");
            lib_->audio()->ui("event:/sfx/ui/map/map_open");
        }
        piles_button_ = PadState::BACK;
        piles_asked_ = true;
        send("{\"cmd\":\"view_map\"}");
        return true;
    }
    if (pad.pressed & PadState::LB) {
        pile = "deck";
        button = PadState::LB;
    } else if (combat_ && !choosing && (pad.pressed & PadState::LT)) {
        pile = "draw";
        button = PadState::LT;
    } else if (combat_ && !choosing && (pad.pressed & PadState::RT)) {
        pile = "discard";
        button = PadState::RT;
    } else if (combat_ && !choosing && (pad.pressed & PadState::RB) && decision_["exhaust_pile_count"].i() > 0) {
        pile = "exhaust";
        button = PadState::RB;
    }
    if (!pile) return false;
    if (button == PadState::LB && lib_->audio()) lib_->audio()->ui("event:/sfx/ui/clicks/ui_click");
    if (lib_->audio()) lib_->audio()->ui("map_open.mp3");
    piles_button_ = button;
    piles_asked_ = true;
    send(format("{\"cmd\":\"view_pile\",\"pile\":\"%s\"}", pile));
    return true;
}

void GameClient::handle_input(const PadState& pad) {
    set_capstone_open(pause_ || piles_ || map_view_ || settings_screen_ || compendium_);
    if (pause_input(pad)) return;
    if (piles_input(pad)) return;
    /* The last command's effects play out first (the game takes no input
     * while its actions run), but for the hand's queued plays. */
    if (combat_ && combat_->busy() && !play_queue_open()) return;
    const std::string& kind = decision_["decision"].str();
    if ((pad.pressed & PadState::START) && !game_over() && kind != "card_select" && kind != "card_reward" &&
        !potions_.active() && !(combat_ && (target_ >= 0 || combat_->busy()))) {
        open_pause();
        return;
    }
    /* NButton's default click/hover sounds, for the screens without their
     * controls' own; hand cards have their own cues, the potions none
     * (NPotionHolder is no NButton). */
    if (!combat_ && lib_->audio() && !(ported_ && ported_->own_ui_sounds()) && !potions_.active()) {
        if (pad.pressed & (PadState::UP | PadState::DOWN | PadState::LEFT | PadState::RIGHT)) lib_->audio()->ui("event:/sfx/ui/clicks/ui_hover");
        if (pad.pressed & PadState::A) lib_->audio()->ui("event:/sfx/ui/clicks/ui_click");
        if (pad.pressed & PadState::B) lib_->audio()->ui("event:/sfx/ui/clicks/ui_back");
    }
    /* The end turn button's hotkey (Y) from the potion slots or the relic
     * row too: they give the focus back and the fight takes it. */
    if (potions_.browsing() && combat_ && kind == "combat_play" && (pad.pressed & PadState::Y)) {
        potions_.close();
        combat_->set_hand_unfocused(false);
    }
    /* The potions (X) on any screen with the top bar. */
    if (potions_.active()) {
        std::string cmd = potions_.input(pad, combat_, decision_["enemies"]);
        if (!cmd.empty()) send(cmd);
        /* closed: the hand's focus back where it was */
        if (!potions_.active() && combat_) combat_->set_hand_unfocused(false);
        return;
    }
    if ((pad.pressed & PadState::X) && !(combat_ && combat_->playing()) && potions_.open()) {
        /* the potions take the focus: the hand's focused card goes back
         * down (NHandCardHolder.OnUnfocus) */
        if (combat_) combat_->set_hand_unfocused(true);
        return;
    }
    if (combat_) {
        combat_input(pad);
        return;
    }
    if (ported_) {
        std::string cmd = ported_->input(pad);
        if (!cmd.empty() && !ftue_instead(cmd)) send(cmd);
        if (game_over() && ((GameOverScreen*)ported_)->done()) menu_requested_ = true;
        return;
    }
    if (game_over()) {
        if (pad.pressed & (PadState::A | PadState::START)) menu_requested_ = true;
        return;
    }
    if (choices_.empty()) return;
    size_t n = choices_.size();
    if (pad.pressed & (PadState::DOWN | PadState::RIGHT)) focus_ = (focus_ + 1) % n;
    if (pad.pressed & (PadState::UP | PadState::LEFT)) focus_ = (focus_ + n - 1) % n;
    if (pad.pressed & (PadState::UP | PadState::DOWN | PadState::LEFT | PadState::RIGHT)) refresh_plain_screen();
    if (pad.pressed & PadState::A) pick(focus_);
    else if ((pad.pressed & PadState::Y) && decision_["decision"].str() == "combat_play") pick(n - 1); /* End turn */
}

/* ---- the plain screen: the decision's choices as a list ---- */

static Control* full_rect(Control* c) {
    c->anchor[SIDE_LEFT] = c->anchor[SIDE_TOP] = 0;
    c->anchor[SIDE_RIGHT] = c->anchor[SIDE_BOTTOM] = 1;
    for (int i = 0; i < 4; ++i) c->offset[i] = 0;
    return c;
}

static Label* text(const std::string& s, float x, float y, int size) {
    Label* l = (Label*)SceneLibrary::create_node("Label");
    l->text = s;
    l->offset[SIDE_LEFT] = x;
    l->offset[SIDE_TOP] = y;
    l->offset[SIDE_RIGHT] = 1800;
    l->offset[SIDE_BOTTOM] = y + size * 1.5f;
    l->add_theme_font_size_override("font_size", size);
    return l;
}

Node* GameClient::plain_screen(const Json& d) {
    Control* root = full_rect((Control*)SceneLibrary::create_node("Control"));
    root->name = "PlainScreen";
    ColorRect* bg = (ColorRect*)SceneLibrary::create_node("ColorRect");
    full_rect(bg);
    bg->color = Color(0.08f, 0.09f, 0.11f);
    root->add_child(bg);
    std::string title = d["decision"].str();
    if (d["event_name"].is_string()) title += ": " + d["event_name"].str();
    const Json& ctx = d["context"];
    if (ctx.is_object()) title += format("   (act %d, floor %d)", ctx["act"].i(), ctx["floor"].i());
    if (title == "game_over") {
        /* The game over screen is not ported: the outcome, and A back to
         * the main menu (the console app's loop). */
        title = d["victory"].b() ? "Victory!" : format("Defeated on floor %d (act %d)", d["floor"].i(), d["act"].i(1));
        root->add_child(text(title, 120, 400, 64));
        root->add_child(text("A: main menu", 120, 520, 40));
        return root;
    }
    /* Under the top bar (80 px) and the relic row (68 px). */
    root->add_child(text(title, 120, 170, 40));
    for (size_t i = 0; i < choices_.size(); ++i) {
        Label* l = text(choices_[i].label, 160, 260 + 56.0f * (float)i, 32);
        l->name = format("Choice%d", (int)i);
        root->add_child(l);
    }
    return root;
}

void GameClient::refresh_plain_screen() {
    if (!screen_ || screen_->name != "PlainScreen") return;
    for (size_t i = 0; i < choices_.size(); ++i) {
        Node* n = screen_->get_node(format("Choice%d", (int)i));
        if (n && n->is_control())
            ((Control*)n)->add_theme_color_override("font_color", i == focus_ ? Color(0.94f, 0.78f, 0.32f)
                                                                                : Color(1, 0.965f, 0.886f));
    }
}

/* ---- FTUEs (scenes/ftue, ftue.h) ---- */

std::string GameClient::ftue_open() const { return ftue_ ? ftue_->id() : std::string(); }

bool GameClient::ftue_pending(const std::string& id) const {
    return std::find(ftues_.begin(), ftues_.end(), id) != ftues_.end();
}

void GameClient::ftue_seen(const std::string& id) {
    std::vector<std::string>::iterator it = std::find(ftues_.begin(), ftues_.end(), id);
    if (it != ftues_.end()) ftues_.erase(it);
    ftues_marked_.push_back(id);
    send_query("{\"cmd\":\"ftue_done\",\"id\":\"" + id + "\"}");
}

void GameClient::accept_tutorials(bool yes) {
    ftues_marked_.push_back("accept_tutorials_ftue");
    if (yes) {
        std::vector<std::string>::iterator it = std::find(ftues_.begin(), ftues_.end(), "accept_tutorials_ftue");
        if (it != ftues_.end()) ftues_.erase(it);
    } else {
        ftues_.clear();
    }
    send_query(yes ? "{\"cmd\":\"accept_tutorials\",\"yes\":true}" : "{\"cmd\":\"accept_tutorials\",\"yes\":false}");
}

CanvasItem* GameClient::screen_item(const char* name) {
    Node* n = screen_ ? screen_->find_unique(name) : NULL;
    if (!n && screen_) n = find_named(screen_, name);
    return n && n->is_canvas_item() ? (CanvasItem*)n : NULL;
}

/* NModalContainer.Add: the FTUE over the run, marked seen as it shows. */
void GameClient::open_ftue(const std::string& id, const std::vector<CanvasItem*>& spotlights, const Vec2* at) {
    if (ftue_) return;
    std::string err;
    ftue_ = new FtuePopup(lib_);
    ftue_node_ = ftue_->build(id, spotlights, at, &err);
    ftue_frames_ = 0;
    if (!ftue_node_) {
        log_warn("ftue: %s", err.c_str());
        delete ftue_;
        ftue_ = NULL;
    } else {
        tree_->root()->add_child(ftue_node_);
        /* NFtue takes the focus: no hand card stays raised over it */
        if (combat_) combat_->set_hand_unfocused(true);
    }
    ftue_seen(id);
}

/* NFtue.CloseFtue; NCombatRulesFtue's last page: NCombatStartBanner. */
void GameClient::close_ftue() {
    if (!ftue_) return;
    std::string id = ftue_->id();
    ftue_->close();
    if (ftue_node_) {
        if (ftue_node_->parent) ftue_node_->parent->remove_child(ftue_node_);
        delete ftue_node_;
    }
    ftue_node_ = NULL;
    delete ftue_;
    ftue_ = NULL;
    if (combat_) {
        combat_->set_paused(false);
        combat_->set_hand_unfocused(false);
    }
    if (id == "combat_rules_ftue" && combat_) combat_->show_start_banner(false);
    const std::string& kind = decision_["decision"].str();
    /* NCannotPlayCardFtue.CloseFtueAndEndTurn: the turn ends (Secret-
     * EndTurnLogicViaFtue: no playable-cards tip) */
    if (id == "cannot_play_card_ftue" && combat_ && kind == "combat_play") send(action("end_turn"));
    /* NMerchantFtue.CloseFtueAndOpenRug */
    if (id == "merchant_ftue" && ported_ && kind == "shop") ((ShopScreen*)ported_)->open_rug();
}

bool GameClient::check_ftues(const PadState& pad) {
    const std::string& kind = decision_["decision"].str();
    /* NTopBar.PotionContainer: a potion more than at the last check */
    int potions = (int)decision_["player"]["potions"].size();
    bool potion_gained = ftue_potions_ >= 0 && potions > ftue_potions_ && decision_["player"].is_object();
    if (decision_["player"].is_object()) ftue_potions_ = potions;
    if (ftues_.empty() || pause_ || piles_ || map_view_ || settings_screen_ || compendium_) return false;
    std::vector<CanvasItem*> none;
    if (combat_rules_wait_) {
        /* CombatManager.StartCombat: NCombatRulesFtue after the first turn
         * starts */
        combat_rules_wait_ = false;
        if (combat_ && kind == "combat_play" && ftue_pending("combat_rules_ftue")) {
            open_ftue("combat_rules_ftue", none);
            return true;
        }
        if (combat_) combat_->show_start_banner();
    }
    if (potion_gained && ftue_pending("obtain_potion_ftue")) {
        open_ftue("obtain_potion_ftue", std::vector<CanvasItem*>(1, screen_item("PotionContainer")));
        return true;
    }
    if (kind == "map_select" && ported_ && ftue_pending("map_select_ftue")) {
        /* NMapScreen.MapFtueCheck: at the act's starting point */
        /* after the rise (a press ends it, and only that) */
        MapScreen* map = (MapScreen*)ported_;
        if (!map->settled()) {
            if (pad.pressed) map->finish_opening();
            return true;
        }
        Control* start = map->start_point();
        if (start) {
            Vec2 at = start->global_transform().xform(start->size * 0.5f);
            open_ftue("map_select_ftue", std::vector<CanvasItem*>(1, start), &at);
        }
        return true;
    }
    if (kind == "rest_site" && ported_ && ftue_pending("rest_site_ftue")) {
        open_ftue("rest_site_ftue", std::vector<CanvasItem*>(1, screen_item("ChoicesContainer")));
        return true;
    }
    if (kind == "shop" && ported_ && ((ShopScreen*)ported_)->inventory_open() && ftue_pending("merchant_ftue")) {
        /* NMerchantInventory.Open marks it seen */
        ftue_seen("merchant_ftue");
        return false;
    }
    if (kind == "card_reward" && ftue_pending("power_card_ftue")) {
        /* NCardRewardSelectionScreen.PowerCardFtueCheck: a Power on offer */
        const Json& cards = decision_["cards"];
        for (size_t i = 0; i < cards.size(); ++i)
            if (cards[i]["type"].str() == "Power") {
                Control* h = ported_ ? ((CardRewardScreen*)ported_)->holder(i) : NULL;
                open_ftue("power_card_ftue", std::vector<CanvasItem*>(1, h));
                return true;
            }
    }
    if (ftue_pending("obtain_relic_ftue")) {
        /* NTreasureRoom / NRewardsScreen.RelicFtueCheck: a relic to take;
         * the tip is about its holder (the singleplayer one, else the
         * collection) or its reward button */
        bool relic = kind == "treasure" && decision_["stage"].str() == "open" && decision_["relics"].size() > 0;
        CanvasItem* spot = NULL;
        if (relic) {
            spot = screen_item("SingleplayerRelicHolder");
            if (!spot || !spot->visible) spot = screen_item("RelicCollection");
        }
        if (kind == "rewards") {
            const Json& rs = decision_["rewards"];
            for (size_t i = 0; i < rs.size() && !relic; ++i)
                if (rs[i]["type"].str() == "relic" && !rs[i]["skipped"].b()) {
                    relic = true;
                    if (ported_) spot = ((RewardsScreen*)ported_)->row_for(rs[i]["index"].i((int)i));
                }
        }
        if (relic) {
            /* the arrow under it: GlobalPosition + (Size.X / 2, Size.Y) */
            Vec2 at;
            bool placed = spot && spot->is_control();
            if (placed) {
                Control* c = (Control*)spot;
                at = c->global_transform().origin + Vec2(c->size.x * 0.5f, c->size.y);
            }
            open_ftue("obtain_relic_ftue", std::vector<CanvasItem*>(1, spot), placed ? &at : NULL);
            return true;
        }
    }
    return false;
}

bool GameClient::ftue_instead(const std::string& command) {
    if (ftues_.empty()) return false;
    const std::string& kind = decision_["decision"].str();
    bool proceed = command.find("\"action\":\"proceed\"") != std::string::npos;
    if (kind == "rewards" && proceed && decision_["terminal"].b() && ftue_pending("combat_reward_ftue")) {
        /* NRewardsScreen: Skip with rewards left, the first time */
        const Json& rs = decision_["rewards"];
        bool left = false;
        for (size_t i = 0; i < rs.size(); ++i)
            if (!rs[i]["skipped"].b()) left = true;
        if (left) {
            open_ftue("combat_reward_ftue", std::vector<CanvasItem*>(1, screen_item("RewardsContainer")));
            return true;
        }
    }
    if (kind == "shop" && (proceed || command.find("\"action\":\"leave_room\"") != std::string::npos) &&
        ftue_pending("merchant_ftue")) {
        /* NMerchantRoom.HideScreen: leaving with the rug never opened (the
         * shop's Proceed is leave_room) */
        open_ftue("merchant_ftue", std::vector<CanvasItem*>(1, screen_item("MerchantButton")));
        return true;
    }
    if (kind == "combat_play" && command.find("\"action\":\"end_turn\"") != std::string::npos &&
        ftue_pending("can_play_cards_ftue")) {
        /* NEndTurnButton.ShouldShowPlayableCardsFtue: a card it could still
         * play; three turns ended with none turn it off */
        const Json& hand = decision_["hand"];
        bool playable = false;
        for (size_t i = 0; i < hand.size(); ++i)
            if (hand[i]["can_play"].b()) playable = true;
        if (playable) {
            open_ftue("can_play_cards_ftue", std::vector<CanvasItem*>(1, screen_item("EnergyCounterContainer")));
            return true;
        }
        if (++ftue_end_turns_ == 3) ftue_seen("can_play_cards_ftue");
    }
    return false;
}

} /* namespace spire */
