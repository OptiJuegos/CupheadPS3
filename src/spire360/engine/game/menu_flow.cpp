#include "menu_flow.h"
#include "../audio/game_audio.h"

#include "../scene/node.h"
#include "../scene/scene.h"
#include "../scene/tree.h"
#include "character_select.h"
#include "confirm_popup.h"
#include "ftue.h"
#include "game_client.h"
#include "profile_screen.h"
#include "timeline_screen.h"
#include "settings_screen.h"
#include "compendium_screen.h"
#include "title_screen.h"
#include "logo_screen.h"
#include "ui_util.h"
#include "loc.h"

namespace spire {

/* the warm-up's share of each frame behind the embark's black (ms): nothing
 * moves there (the room under it draws, and the mix has its own thread) */
const double MenuFlow::EMBARK_WARM_MS = 80.0;

/* a character's portrait scene on the character select */
static std::string char_select_bg(const std::string& id) {
    return "scenes/screens/char_select/char_select_bg_" + lower(id) + ".tscn";
}

/* what the character the timeline just unlocked shows at its unlock's end
 * (none without one) */
static std::vector<std::string> unlock_paths(const Json& characters, const Json& menu) {
    if (!menu["pending_unlock"].is_string()) return std::vector<std::string>();
    std::vector<std::string> out = CharacterSelectScreen::shown_paths(characters, menu["pending_unlock"].str());
    out.push_back("images/packed/character_select/char_select_lock3_unlocked.png");
    return out;
}

MenuFlow::MenuFlow(SceneLibrary* lib, SceneTree* tree, GameClient* game, const std::string& version)
    : lib_(lib), tree_(tree), game_(game), version_(version), logo_(NULL), logo_node_(NULL), title_(new TitleScreen(lib)), title_node_(NULL),
      chars_(new CharacterSelectScreen(lib)), confirm_(NULL), timeline_(NULL), profiles_(NULL), settings_(NULL), settings_seen_(0), language_seen_(0), compendium_(NULL), screen_node_(NULL),
      screen_(TITLE), chars_version_(0), decisions_seen_(0), embark_wait_(0), embark_share_(-1), embarking_(false), starting_(false), in_run_(false),
      quit_(false), leaving_run_(false), menu_ready_(false), title_waiting_(false) {
    run_released_ = false;
    menus_warmed_ = false;
    embark_black_at_ = -1;
    tutorials_ = NULL;
    tutorials_node_ = NULL;
    ascension_ = NULL;
    ascension_node_ = NULL;
    /* SettingsSave.Language (LocManager.Initialize); English when none */
    const Json saved = Loc::settings_save();
    if (saved["language"].is_string()) Loc::set_language(saved["language"].str());
    /* NGame: the saved volumes before the first sound (SettingsSave's 0.5
     * each when there is no file); the logic's settings answer follows */
    GameClient::apply_volumes(lib, saved["volume_master"].f(0.5f), saved["volume_bgm"].f(0.5f),
                              saved["volume_sfx"].f(0.5f), saved["volume_ambience"].f(0.5f));
    /* NGame.LaunchMainMenu: the logo first unless the settings skip it */
    if (!LogoScreen::skip_intro()) {
        std::string err;
        logo_ = new LogoScreen(lib);
        logo_node_ = logo_->build(&err);
        if (logo_node_) {
            tree_->root()->add_child(logo_node_);
        } else {
            delete logo_;
            logo_ = NULL;
        }
    }
    if (!logo_) title_waiting_ = true;
    lib_->warm(menu_files());
    /* The game data loads while the logo plays; the last profile is read
     * as the game does at start-up, before the menu shows. */
    game_->request_characters();
    game_->request("{\"cmd\":\"select_profile\",\"profile\":0}");
}

/* The menus' scene files and textures read while the logo plays, so the
 * title does not stop to read them as it first shows; again on a run's game
 * over screen, whose run's own took their room (release_run). */
Json MenuFlow::menu_files() {
    Json first = Json::make_array();
    first.append(Json::make_string("scenes/screens/main_menu.tscn"));
    first.append(Json::make_string("scenes/screens/character_select_screen.tscn"));
    first.append(Json::make_string("scenes/screens/char_select/char_select_button.tscn"));
    first.append(Json::make_string("scenes/screens/char_select/char_select_bg_ironclad.tscn"));
    /* the character select's info panel: its starting relic's atlases and
     * its text's pages (kept once read; the run's top bar uses them too) */
    first.append(Json::make_string("images/atlases/relic_atlas.png"));
    first.append(Json::make_string("images/atlases/relic_outline_atlas.png"));
    first.append(Json::make_string("fonts/spectral_bold.ttf#page0"));
    first.append(Json::make_string("fonts/spectral_bold.ttf#page1"));
    /* The logo and the logic's first answer leave 15 s or more with little
     * to draw and 250 MB free: every menu's pages made then, not when they
     * first show. The title's text (its first frame made 12 of these
     * pages, 55-60 ms each on the console: 1 s), the title's backdrop,
     * every character's portrait and skeleton for the character select
     * (each made as it was first picked: 0.36-0.8 s frames, rp112), then
     * the new run's Neow. A texture's making cannot be split (the GPU's
     * tiling copies a whole level at once), so each is one long frame of
     * the logo instead of one of the menus; the textures' budget follows
     * the memory free and keeps them. */
    static const char* const MENU_FILES[] = {
        "scenes/backgrounds/main_menu_bg.tscn",
        "scenes/screens/char_select/char_select_bg_silent.tscn",
        "scenes/screens/char_select/char_select_bg_defect.tscn",
        "scenes/screens/char_select/char_select_bg_regent.tscn",
        "scenes/screens/char_select/char_select_bg_necrobinder.tscn",
        "scenes/screens/char_select/char_select_bg_random_character.tscn",
        "fonts/spectral_bold.ttf#page2", "fonts/spectral_bold.ttf#page3",
    };
    for (size_t i = 0; i < sizeof(MENU_FILES) / sizeof(MENU_FILES[0]); ++i)
        first.append(Json::make_string(MENU_FILES[i]));
    for (int page = 0; page < 8; ++page) {
        first.append(Json::make_string(format("fonts/kreon_regular.ttf#page%d", page)));
        first.append(Json::make_string(format("fonts/kreon_bold.ttf#page%d", page)));
    }
    /* every character's embark transition (NCharacterSelectScreen's
     * FadeOut with CharacterSelectTransitionPath): its shader's textures
     * made at its first frame stopped it partway (rp114) */
    static const char* const TRANSITIONS[] = { "ironclad", "silent", "defect", "regent", "necrobinder" };
    for (size_t i = 0; i < sizeof(TRANSITIONS) / sizeof(TRANSITIONS[0]); ++i)
        first.append(Json::make_string(format("materials/transitions/%s_transition_mat.tres", TRANSITIONS[i])));
    std::vector<std::string> run_start = GameClient::run_start_files();
    for (size_t i = 0; i < run_start.size(); ++i) first.append(Json::make_string(run_start[i]));
    return first;
}

/* A run over (its game over screen, then back at the menu; Save and Quit):
 * its caches let go (the unused skeletons, the warm-up's unused parses, its
 * sounds and kept music), then the menus' pages read again. The console's
 * memory free fell to 21 MB as the title came back after a game over, and
 * the character select, whose pages the run had pushed out, made each again
 * as it was used (0.3-0.75 s frames, rp113). */
void MenuFlow::release_run(bool warm_scenes) {
    SceneLibrary::MemoryStats was = lib_->memory_stats();
    lib_->release_run(warm_scenes);
    if (lib_->audio()) lib_->audio()->release_run();
    SceneLibrary::MemoryStats now = lib_->memory_stats();
    log_diag("run end: skeletons %.1f -> %.1f MB, parsed scenes %.1f -> %.1f MB, the sounds kept let go%s",
             was.skeleton_bytes / 1048576.0, now.skeleton_bytes / 1048576.0, was.scene_bytes / 1048576.0,
             now.scene_bytes / 1048576.0, menus_warmed_ ? "" : "; the menus read again");
    if (!menus_warmed_) {
        menus_warmed_ = true;
        lib_->warm(menu_files());
        const Json& cs = game_->characters()["characters"];
        Json bgs = Json::make_array();
        for (size_t i = 0; i < cs.size(); ++i) bgs.append(Json::make_string(char_select_bg(cs[i]["id"].str())));
        lib_->warm(bgs);
    }
}

MenuFlow::~MenuFlow() {
    if (logo_node_) {
        if (logo_node_->parent) logo_node_->parent->remove_child(logo_node_);
        delete logo_node_;
    }
    delete logo_;
    close_screen();
    if (title_node_) {
        if (title_node_->parent) title_node_->parent->remove_child(title_node_);
        delete title_node_;
    }
    title_->detach();
    delete title_;
    delete chars_;
}

void MenuFlow::note(const std::string& e) { event_ = event_.empty() ? e : event_ + "; " + e; }

std::string MenuFlow::take_event() {
    std::string e = event_;
    event_.clear();
    return e;
}

void MenuFlow::show_title() {
    std::string err;
    if (!title_node_) {
        title_node_ = title_->build(version_, &err);
        if (title_node_) tree_->root()->add_child(title_node_);
        else event_ = "main menu: " + err;
    }
    if (menu_ready_) title_->set_menu(menu_);
    title_->set_covered(false);
    if (lib_->audio()) lib_->audio()->menu();
    tree_->layout();
}

/* NLanguageDropdown.OnDropdownItemSelected: NGame.Relocalize, then the
 * settings menu opened again. The title (behind) and an open settings
 * screen are built again in the new language; the menus' data (characters,
 * timeline, ...) is asked for again. */
void MenuFlow::relocalize() {
    std::string err;
    if (title_node_) {
        if (title_node_->parent) title_node_->parent->remove_child(title_node_);
        title_->detach();
        delete title_node_;
        title_node_ = title_->build(version_, &err);
        if (title_node_) {
            tree_->root()->add_child(title_node_);
            title_->set_menu(menu_);
        }
    }
    if (screen_ == SETTINGS && settings_) {
        if (screen_node_) {
            if (screen_node_->parent) screen_node_->parent->remove_child(screen_node_);
            delete screen_node_;
        }
        delete settings_;
        settings_ = new SettingsScreen(lib_);
        screen_node_ = settings_->build(game_->settings(), &err);
        settings_seen_ = game_->settings_version();
        if (screen_node_) tree_->root()->add_child(screen_node_);
    } else if (screen_node_) {
        /* the submenu stays over the title */
        tree_->root()->remove_child(screen_node_);
        tree_->root()->add_child(screen_node_);
    }
    if (title_node_ && screen_ != TITLE) {
        title_->set_covered(true);
        title_->set_submenu(true);
    }
    game_->send_query("{\"cmd\":\"main_menu\"}");
    tree_->layout();
}

void MenuFlow::close_ascension() {
    if (ascension_node_) {
        if (ascension_node_->parent) ascension_node_->parent->remove_child(ascension_node_);
        delete ascension_node_;
        ascension_node_ = NULL;
    }
    delete ascension_;
    ascension_ = NULL;
}

void MenuFlow::embark() {
    last_character_ = chars_->selected();
    /* NCharacterSelectScreen.BeginRun: NAudioManager.StopMusic, then the
     * character's transition sound and FadeOut (the menu's music played on
     * through the transition and the black, rp114) */
    if (lib_->audio()) lib_->audio()->stop_music();
    game_->embark_wipe(chars_->character());
    note(format("run: %s, ascension %d", chars_->character().c_str(), chars_->ascension()));
    if (menu_.is_null()) game_->start_run(chars_->character(), format("%08X", chaotic_rand()));
    else game_->start_game_run(chars_->character(), chars_->ascension(), game_->run_seed());
    begin_run();
    embarking_ = true;
}

/* The submenu over the title goes; the title takes the pad again. */
void MenuFlow::close_screen() {
    /* before the nodes: its open screen's node is under the compendium's */
    delete compendium_;
    compendium_ = NULL;
    if (screen_node_) {
        if (screen_node_->parent) screen_node_->parent->remove_child(screen_node_);
        delete screen_node_;
        screen_node_ = NULL;
        if (screen_ == CHARACTERS) chars_->detach();
    }
    delete confirm_;
    confirm_ = NULL;
    if (tutorials_node_) {
        if (tutorials_node_->parent) tutorials_node_->parent->remove_child(tutorials_node_);
        delete tutorials_node_;
        tutorials_node_ = NULL;
    }
    delete tutorials_;
    tutorials_ = NULL;
    close_ascension();
    delete timeline_;
    timeline_ = NULL;
    delete profiles_;
    profiles_ = NULL;
    delete settings_;
    settings_ = NULL;
    delete compendium_;
    compendium_ = NULL;
    screen_ = TITLE;
    title_->set_covered(false);
    title_->set_submenu(false);
}

void MenuFlow::begin_run() {
    starting_ = true;
    run_released_ = false;
    menus_warmed_ = false;
    embark_black_at_ = -1;
    if (screen_ == CHARACTERS) chars_->set_starting();
    title_->set_covered(true);
    decisions_seen_ = game_->decision_count();
}

void MenuFlow::open_timeline() {
    std::string err;
    timeline_ = new TimelineScreen(lib_);
    screen_node_ = timeline_->build(&err);
    if (!screen_node_) {
        event_ = "timeline: " + err;
        delete timeline_;
        timeline_ = NULL;
        return;
    }
    screen_ = TIMELINE;
    title_->set_covered(true);
    title_->set_submenu(true);
    tree_->root()->add_child(screen_node_);
    game_->request("{\"cmd\":\"timeline\"}");
}

void MenuFlow::handle_answer(const Json& a) {
    const std::string& type = a["type"].str();
    note("answer: " + type);
    if (type == "main_menu") {
        menu_ready_ = true;
        menu_ = a;
        /* the character the timeline just unlocked: what its unlock's end
         * shows read while the title shows (its portrait, icon and relic at
         * once were 1.2 s of reads on the console: rp107) */
        std::vector<std::string> unlock = unlock_paths(game_->characters(), menu_);
        if (!unlock.empty()) {
            Json paths = Json::make_array();
            for (size_t i = 0; i < unlock.size(); ++i) paths.append(Json::make_string(unlock[i]));
            lib_->warm(paths);
        }
        title_->set_menu(menu_);
        chars_->set_progress(menu_);
        if (screen_ == ABANDON) close_screen();
        if (profiles_) profiles_->set_menu(menu_);
    } else if (compendium_ && CompendiumScreen::is_answer(type)) {
        compendium_->set_answer(a);
    } else if (type == "timeline") {
        if (timeline_) timeline_->set_data(a);
    } else if (type == "profiles") {
        if (profiles_) profiles_->set_profiles(a);
    } else if (type == "error") {
        menu_ready_ = true;
        note("logic: " + a["message"].str());
        /* No profile could be read: the menu without one (or the last one,
         * the buttons waiting for it after a run). */
        if (menu_.is_null() || !title_->menu_known()) title_->set_menu(menu_);
        if (starting_) {
            /* The run could not start (a bad save): back to the menu. */
            starting_ = false;
            if (embark_share_ >= 0) lib_->set_warm_share(embark_share_);
            embark_share_ = -1;
            if (screen_ == CHARACTERS) close_screen();
            title_->set_covered(false);
            game_->request("{\"cmd\":\"main_menu\"}");
        }
    }
}

bool MenuFlow::update(const PadState& in) {
    PadState pad = in;
    /* The logic's answers to the menus. */
    Json answer;
    while (game_->take_answer(&answer)) handle_answer(answer);
    if (game_->language_version() != language_seen_) {
        language_seen_ = game_->language_version();
        if (!in_run_ && !logo_) relocalize();
    }
    if (game_->characters_version() != chars_version_) {
        chars_version_ = game_->characters_version();
        chars_->set_data(game_->characters());
    }

    if (logo_ || title_waiting_) {
        /* The logic's start (its ready, the profile's main_menu) is read
         * meanwhile: the menu waits for it. */
        game_->update(PadState());
    }
    if (logo_) {
        /* the logo holds its last look until the menu can show */
        logo_->set_ready(menu_ready_);
        logo_->input(pad);
        if (logo_->done() && menu_ready_) {
            logo_node_->parent->remove_child(logo_node_);
            delete logo_node_;
            logo_node_ = NULL;
            delete logo_;
            logo_ = NULL;
            show_title();
        }
        return !quit_;
    }
    if (title_waiting_) {
        if (!menu_ready_) return !quit_;
        title_waiting_ = false;
        show_title();
    }

    if (in_run_) {
        game_->update(pad);
        /* the game over screen: the run's caches go, the menus read meanwhile */
        if (game_->game_over() && !run_released_) {
            run_released_ = true;
            release_run(true);
        }
        if (game_->menu_requested()) {
            /* Back to the main menu: after a game over the run is let go
             * here (Save and Quit has done it already). */
            bool over = game_->game_over();
            /* NGameOverScreen.OnMainMenuButtonPressed: to the timeline
             * when the run discovered an epoch. */
            bool timeline = over && game_->decision()["progress"]["discovered_epochs"].size() > 0;
            game_->clear_screen();
            in_run_ = false;
            /* the room's skeletons are free now; Save and Quit's run is let
             * go here (the parses the menus' warm-up just made stay) */
            release_run(!run_released_);
            run_released_ = true;
            if (over) game_->request("{\"cmd\":\"return_to_menu\"}");
            close_screen();
            /* the profile's menu comes again (return_to_menu's answer, or
             * Save and Quit's, read next): the buttons wait for it */
            menu_ready_ = false;
            if (title_node_) title_->forget_menu();
            show_title();
            note("main menu");
            if (timeline) open_timeline();
        }
        return !quit_;
    }

    if (!starting_) {
        std::string err;
        switch (screen_) {
        case TITLE: {
            TitleScreen::Action a = title_->input(pad);
            if (a == TitleScreen::QUIT) quit_ = true;
            else if (a == TitleScreen::CONTINUE) {
                note("continue");
                game_->continue_run();
                begin_run();
                embarking_ = false;
            } else if (a == TitleScreen::ABANDON) {
                confirm_ = new ConfirmPopup(lib_);
                screen_node_ = confirm_->build(&err);
                if (screen_node_) {
                    screen_ = ABANDON;
                    title_->set_covered(true);
                    tree_->root()->add_child(screen_node_);
                } else {
                    delete confirm_;
                    confirm_ = NULL;
                }
            } else if (a == TitleScreen::SINGLEPLAYER) {
                screen_node_ = chars_->build(game_->characters(), last_character_, &err);
                if (screen_node_) {
                    /* every character's portrait read while the screen
                     * shows (each read as it was picked stopped the menu,
                     * and its sound, 0.2-0.3 s on the console), then the
                     * run's first screen (Neow): the embark's black has
                     * nothing left to read */
                    Json bgs = Json::make_array();
                    const Json& cs = game_->characters()["characters"];
                    for (size_t i = 0; i < cs.size(); ++i)
                        bgs.append(Json::make_string(char_select_bg(cs[i]["id"].str())));
                    lib_->warm(bgs);
                    /* a character just unlocked shows 1.3 s on, at the
                     * unlock's end: before the run's first screen */
                    lib_->warm_first(unlock_paths(game_->characters(), menu_));
                    game_->warm_run_start();
                    screen_ = CHARACTERS;
                    chars_->set_progress(menu_);
                    title_->set_covered(true);
                    title_->set_submenu(true);
                    tree_->root()->add_child(screen_node_);
                } else {
                    event_ = "character select: " + err;
                }
            } else if (a == TitleScreen::TIMELINE) {
                open_timeline();
            } else if (a == TitleScreen::COMPENDIUM) {
                compendium_ = new CompendiumScreen(lib_);
                screen_node_ = compendium_->build("", &err);
                if (screen_node_) {
                    screen_ = COMPENDIUM;
                    title_->set_covered(true);
                    title_->set_submenu(true);
                    tree_->root()->add_child(screen_node_);
                    game_->send_query(CompendiumScreen::first_query());
                } else {
                    event_ = "compendium: " + err;
                    delete compendium_;
                    compendium_ = NULL;
                }
            } else if (a == TitleScreen::SETTINGS) {
                settings_ = new SettingsScreen(lib_);
                screen_node_ = settings_->build(game_->settings(), &err);
                if (screen_node_) {
                    screen_ = SETTINGS;
                    settings_seen_ = game_->settings_version();
                    title_->set_covered(true);
                    title_->set_submenu(true);
                    tree_->root()->add_child(screen_node_);
                } else {
                    event_ = "settings: " + err;
                    delete settings_;
                    settings_ = NULL;
                }
            } else if (a == TitleScreen::PROFILES) {
                profiles_ = new ProfileScreen(lib_);
                screen_node_ = profiles_->build(&err);
                if (screen_node_) {
                    screen_ = PROFILES;
                    profiles_->set_menu(menu_);
                    title_->set_covered(true);
                    title_->set_submenu(true);
                    tree_->root()->add_child(screen_node_);
                    game_->request("{\"cmd\":\"profiles\"}");
                } else {
                    event_ = "profiles: " + err;
                    delete profiles_;
                    profiles_ = NULL;
                }
            }
            break;
        }
        case CHARACTERS: {
            if (ascension_) {
                /* its "Got it!": MarkFtueAsComplete as it closes */
                if (ascension_->input(pad)) {
                    close_ascension();
                    game_->ftue_seen("ascension_singleplayer_ftue");
                }
                break;
            }
            if (!menu_.is_null() && game_->ftue_pending("ascension_singleplayer_ftue")) {
                ascension_ = new FtuePopup(lib_);
                ascension_node_ = ascension_->build("ascension_singleplayer_ftue", std::vector<CanvasItem*>(), NULL, &err);
                if (ascension_node_) {
                    tree_->root()->add_child(ascension_node_);
                    break;
                }
                delete ascension_;
                ascension_ = NULL;
                game_->ftue_seen("ascension_singleplayer_ftue");
            }
            if (tutorials_) {
                /* NAcceptTutorialsFtue: Yes keeps the tutorials, No turns
                 * them off; either way the Embark goes on */
                ConfirmPopup::Action t = tutorials_->input(pad);
                if (t == ConfirmPopup::NONE) break;
                game_->accept_tutorials(t == ConfirmPopup::YES);
                if (tutorials_node_->parent) tutorials_node_->parent->remove_child(tutorials_node_);
                delete tutorials_node_;
                tutorials_node_ = NULL;
                delete tutorials_;
                tutorials_ = NULL;
                embark();
                break;
            }
            CharacterSelectScreen::Action a = chars_->input(pad);
            /* the unlock animation's end: PendingCharacterUnlock cleared */
            std::string unlock_cmd = chars_->take_command();
            if (!unlock_cmd.empty()) game_->request(unlock_cmd);
            if (a == CharacterSelectScreen::BACK) {
                last_character_ = chars_->selected();
                close_screen();
            } else if (a == CharacterSelectScreen::EMBARK) {
                if (!menu_.is_null() && game_->ftue_pending("accept_tutorials_ftue")) {
                    /* NCharacterSelectScreen.OnEmbarkPressed: the first time,
                     * whether to show the tutorials */
                    tutorials_ = new ConfirmPopup(lib_);
                    tutorials_node_ = tutorials_->build_scene("scenes/ftue/accept_tutorials_ftue.tscn",
                                                              Loc::get("main_menu_ui", "ENABLE_TUTORIALS.title"),
                                                              Loc::get("main_menu_ui", "ENABLE_TUTORIALS.description"), &err);
                    if (tutorials_node_) {
                        tree_->root()->add_child(tutorials_node_);
                        break;
                    }
                    delete tutorials_;
                    tutorials_ = NULL;
                }
                embark();
            }
            break;
        }
        case ABANDON: {
            ConfirmPopup::Action a = confirm_->input(pad);
            if (a == ConfirmPopup::YES) {
                /* NMainMenu.AbandonRun: the menu refreshes on the answer. */
                note("abandon run");
                game_->request("{\"cmd\":\"abandon_run\"}");
                set_visible(screen_node_, false);
            } else if (a == ConfirmPopup::NO) {
                close_screen();
            }
            break;
        }
        case TIMELINE: {
            std::string cmd;
            TimelineScreen::Action a = timeline_->input(pad, &cmd);
            if (!cmd.empty()) game_->request(cmd);
            if (a == TimelineScreen::BACK) {
                /* OnSubmenuHidden: the menu's buttons refresh. */
                close_screen();
                game_->request("{\"cmd\":\"main_menu\"}");
            }
            break;
        }
        case PROFILES: {
            std::string cmd;
            ProfileScreen::Action a = profiles_->input(pad, &cmd);
            if (!cmd.empty()) game_->request(cmd);
            if (a == ProfileScreen::BACK) close_screen();
            break;
        }
        case COMPENDIUM: {
            std::string cmd;
            CompendiumScreen::Action a = compendium_->input(pad, &cmd);
            if (!cmd.empty()) game_->send_query(cmd);
            if (a == CompendiumScreen::BACK) close_screen();
            break;
        }
        case SETTINGS: {
            std::string cmd;
            if (game_->settings_version() != settings_seen_) {
                settings_seen_ = game_->settings_version();
                settings_->set_settings(game_->settings());
            }
            SettingsScreen::Action a = settings_->input(pad, &cmd);
            if (!cmd.empty()) game_->send_query(cmd);
            if (a == SettingsScreen::BACK) close_screen();
            break;
        }
        }
    }

    game_->update(PadState());
    /* Behind the embark's black nothing moves: the warm-up reads more each
     * frame (the run's first screen first, while the logic makes the
     * run; GameClient::embark_wipe) */
    if (starting_ && embarking_ && !game_->embark_wiping() && embark_share_ < 0) {
        embark_share_ = lib_->warm_share();
        lib_->set_warm_share(EMBARK_WARM_MS);
        if (game_->decision_count() == decisions_seen_) game_->warm_run_start();
    }
    /* The run's first screen behind the black until the run's sets
     * (PreloadManager.LoadRunAssets) and its act's music are read: it faded
     * in as they were read, each texture's making a long frame of Neow's
     * room (2.9 s of them over 250 frames, rp113). EMBARK_WAIT_MS at most;
     * the frames' count for the tools that never draw. */
    if (starting_ && embarking_ && game_->decision_count() != decisions_seen_ && !game_->embark_wiping()) {
        if (embark_black_at_ < 0) embark_black_at_ = clock_ms();
        bool busy = game_->warming() || game_->music_reading();
        double held = clock_ms() - embark_black_at_;
        if (busy && ++embark_wait_ < EMBARK_WAIT_FRAMES && held < EMBARK_WAIT_MS) return !quit_;
        log_diag("run start: the black held %.0f ms after the first screen came%s", held,
                 busy ? " (still reading: shown at the limit)" : "");
    }
    if (starting_ && game_->decision_count() != decisions_seen_ && !game_->embark_wiping()) {
        /* The run's first screen (once the embark wipe is black and the
         * run's assets are read: NCharacterSelectScreen awaits
         * PreloadManager.LoadRunAssets): the menus go, the room fades in,
         * its sounds (Neow's welcome) and music with it. */
        embark_wait_ = 0;
        if (embark_share_ >= 0) lib_->set_warm_share(embark_share_);
        embark_share_ = -1;
        game_->end_embark_wipe();
        close_screen();
        if (title_node_) {
            if (title_node_->parent) title_node_->parent->remove_child(title_node_);
            delete title_node_;
            title_node_ = NULL;
            title_->detach();
        }
        starting_ = false;
        in_run_ = true;
    }
    return !quit_;
}

} /* namespace spire */
