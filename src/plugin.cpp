// plugin.cpp  --  GTA6 Custom Radio, a VISE plugin (GTA VI 1.0.2.1, PC runners)
//
// Built on mastersword64/GTA6-FM (PS5 payload), ported to a VISE .asi plugin.
//
// What changed from the PS5 version and why:
//   * PS5 game hooks (radio-wheel clone, silent-audio cave, name-capture cave, pad reads) used
//     hard-coded PPSA38500 eboot addresses. PC runners execute the Xbox build of 1.0.2.1, where
//     every one of those addresses is different, so none of them are used here.
//   * Instead the game side uses VISE's verified natives:
//       PLAYER_PED_ID / GET_VEHICLE_PED_IS_USING   -> "am I in a vehicle"
//       AUDIO::_SET_ENTITY_RADIO_VOLUME (h,f32,b)  -> silence the car radio while Custom plays
//       AUDIO::_GET_PLAYER_RADIO_STATION_HASH (->u32) -> optional "Radio Off = Custom" mode
//   * Audio plays straight from the game process (waveOut), see radio_engine.cpp.
//
// Files (created on first run next to the plugin):   plugins\gta6-custom-radio\
//   radio.ini     settings + key/button bindings
//   music\        your own mp3 / flac / wav / ogg / mp4 / m4a / aac / wma files (sub-folders scanned)
//   logo.png      optional: Custom's logo on the wheel (see custom_logo.cpp)
//   radio.log     this plugin's log (also mirrored into vise.log)

#include "custom_logo.hpp"
#include "logo_off.hpp"
#include "radio_engine.hpp"
#include "vehicle_music.hpp"
#include "spotify_dialogue.hpp"
#include "wheel_probe.hpp"
#include "wheel_inject.hpp"
#include "world_mix.hpp"
#include "text_hook.hpp"
#include "meta_hook.hpp"
#include "song_hook.hpp"
#include "station_controls.hpp"
#include "overlay.hpp"
#include "menu_settings.hpp"
#include "menu_pause_row.hpp"
#include <shellapi.h>
#include <objbase.h>
#include <shobjidl.h>
#include "radio_volume_hook.hpp"
#include "real_station.hpp"
#include "radio_objects.hpp"
#include "game_audio.hpp"
#include "ds_pad.hpp"
#include "spotify_capture.hpp"
#include "youtube.hpp"
#include "plex.hpp"
#include "subsonic.hpp"
#include "spotify.hpp"
#include "level.hpp"
#include "lyrics.hpp"
#include "cover_art.hpp"
#include "wheel_hold.hpp"

#include <vise_game.hpp>
#include "spotify_game_signals.hpp"
#include "spotify_route.hpp"
#include "parked_volume.hpp"

#include <windows.h>
#include <tlhelp32.h>
#include <xinput.h>

#include <algorithm>
#include <bitset>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <random>
#include <deque>
#include <iterator>
#include <map>
#include <memory>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <set>
#include <unordered_set>
#include <vector>

namespace {

namespace N = vise::natives;

// ---- logging (thread-safe; worker thread lines are forwarded to vise.log from the tick) ------
vise::Host g_host(nullptr);
std::mutex g_log_mx;
std::deque<std::string> g_log_queue;
FILE* g_log_file = nullptr;

// Keep one previous run for reports collected after a restart. An empty
// startup must not displace the last useful log. Never truncate on error.
FILE* start_radio_log(const std::wstring& dir)
{
    const auto current=dir+L"\\radio.log";
    const auto previous=current+L".1";
    WIN32_FILE_ATTRIBUTE_DATA info{};
    if(GetFileAttributesExW(current.c_str(),GetFileExInfoStandard,&info)){
        if(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT))return nullptr;
        if(info.nFileSizeLow || info.nFileSizeHigh)
            MoveFileExW(current.c_str(),previous.c_str(),MOVEFILE_REPLACE_EXISTING);
    }
    return _wfopen(current.c_str(),L"a");
}

void logf(const char* fmt, ...)
{
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(g_log_mx);
    if (g_log_file) {
        SYSTEMTIME t;
        GetLocalTime(&t);
        std::fprintf(g_log_file, "[%02d:%02d:%02d] %s\n", t.wHour, t.wMinute, t.wSecond, buf);
        std::fflush(g_log_file);
    }
    if (g_log_queue.size() < 256) g_log_queue.emplace_back(buf);
}

void flush_log_to_host()
{
    std::deque<std::string> q;
    {
        std::lock_guard<std::mutex> lk(g_log_mx);
        q.swap(g_log_queue);
    }
    for (auto& s : q) g_host.log(VISE_LOG_INFO, s);
}

// ---- config ------------------------------------------------------------------------------

struct Config {
    bool radio_off_mode = false;     // mode=radio_off
    bool wheel_mode = true;          // mode=wheel: Custom station on the radio wheel
    std::string station_name = "Custom";
    bool custom_text = true;
    int  station_icon = -1;
    std::string custom_logo = "logo.png";   // picture in the data folder; shown as Custom's logo if it exists
    bool mute_game_radio = true;
    bool shuffle = true;
    bool remember_position = false;   // start on the song and place you left (#94)
    bool logo_hook = false;           // without VISE pictures: put the logo in through DirectStorage (#119, #101)
    int repeat_count = 1;                             // repeat (issue #57): times the song plays again; 0 = until you stop it
    bool radio_clock = true;
    int  volume = 90;
    int  start_station = 0;
    bool pause_unfocused = false;
    bool exit_game_menu = false;   // optional pause action, read once on startup
    bool show_song = true;               // put the song playing on Custom in its wheel label
    bool song_lines = true;              // the wheel's own song title / artist lines for Custom
    std::string wheel_text = "{station}";   // Custom's wheel label while a song plays
    int  song_max_chars = 40;            // longest title / artist / song text on the wheel (0 = no limit)
    int  key_toggle = 0, key_pause = VK_PAUSE, key_next = VK_NEXT, key_prev = VK_PRIOR;
    int  key_next_track = VK_END, key_prev_track = VK_HOME;
    int  key_vol_up = VK_OEM_PLUS, key_vol_down = VK_OEM_MINUS;
    WORD pad_toggle = 0;   // not needed in wheel mode
    WORD pad_pause = 0;
    WORD pad_next_track = 0;
    WORD pad_prev_track = 0;
    WORD pad_next = 0;   // next music source (Local / YouTube links), any time; X on the open wheel does it too
    WORD pad_prev = 0;
    WORD pad_vol_up = 0, pad_vol_down = 0, pad_shuffle = 0, pad_repeat = 0;
    int  scrub_step = 5;                              // seconds per step
    int  key_scrub_fwd = 'O', key_scrub_back = 'U';
    int  key_shuffle = 0, key_repeat = 0;
    bool song_bar = true;                             // progress bar (needs the .luau script)
    float bar_x = 0.4350f, bar_y = 0.2850f, bar_w = 0.1220f, bar_h = 0.0055f, bar_text = 0.0250f;
    float speaker_bar_x = 0.4350f, speaker_bar_y = 0.2800f;   // the bar under a speaker's menu
    uint32_t bar_color = 0xFD8AB4FF;                  // RRGGBBAA
    bool lyrics = false;                              // current line at the bottom of the screen (LRCLIB); off by default
    float lyrics_x = 0.50f, lyrics_y = 0.94f, lyrics_size = 0.021f;
    uint32_t lyrics_color = 0xFFD9A0FF, lyrics_bg = 0x00000000;   // RRGGBBAA
    bool lyrics_shadow = true;
    bool lyrics_italic = true;
    int  lyrics_weight = 400;                         // GDI weight (100 thin .. 900 heavy)
    bool lyrics_track = false;                        // "Title|Artist: " before the lyric line
    bool lyrics_note = true;                          // the music note before the lyric line
    int  lyrics_title_chars = 20;                     // longest title in that prefix (0 = no limit)
    int  lyrics_artist_chars = 16;                    // longest artist in that prefix (0 = no limit)
    int  lyrics_max_chars = 90;
    int  lyrics_offset_ms = 0;                        // positive delays the lyrics
    std::string lyrics_font;                          // font face; empty = Segoe UI / Microsoft YaHei UI
    bool cover_art = true;                            // the song's cover picture on the "Now playing" card
    bool wheel_volume = true;                         // Y/B on the open radio wheel = volume
    bool show_controls = true;                        // controls box in the bottom-left while the wheel is open
    int button_names = 0;                             // 0 = from the controller in use, 1 = PlayStation, 2 = Xbox
    WORD pad_wheel_vol_up = XINPUT_GAMEPAD_Y, pad_wheel_vol_down = XINPUT_GAMEPAD_B;
    WORD pad_wheel_source = XINPUT_GAMEPAD_X;          // next music source while the wheel is open
    WORD pad_wheel_next_track = XINPUT_GAMEPAD_DPAD_UP;
    WORD pad_wheel_prev_track = XINPUT_GAMEPAD_DPAD_DOWN;
    // Held on the open wheel: play / pause, next / previous source. A hold button may also be a
    // wheel song button; its tap then skips the song on release (wheel_hold.hpp).
    WORD pad_wheel_pause = 0, pad_wheel_hold_next_source = 0, pad_wheel_hold_prev_source = 0;
    WORD pad_wheel_hold_repeat = XINPUT_GAMEPAD_RIGHT_THUMB;   // hold R3 on the open wheel: repeat the song playing
    float pause_hold_seconds = 2.0f, repeat_hold_seconds = 2.0f, source_hold_seconds = 4.0f;   // 0 = on press
    // controls_preset, for the controls box: 0 custom (keys and buttons), 1 keyboard (keys only),
    // 2 xbox / dualsense (buttons only), 3 auto (whichever was used last).
    int controls_device = 0;
    int  volume_step = 5;
    int  game_radio_volume = 100;                     // game stations, 0..100
    float vol_bar_height = 0.085f;
    float vol_bar_seconds = 2.0f;
    int   now_playing = 1;                           // "Now playing" card: 0 off, 1 after a skip, 2 every song
    float now_playing_seconds = 4.0f, now_playing_x = 0.0165f, now_playing_y = 0.695f;
    int  media_slider = 1;                            // which game volume slider is Media (radio)
    bool spotify_auto_car = false, spotify_keep_pause = false, spotify_exit_y = true;
    int spotify_dialogue_volume = 25;
    int spotify_call_volume = 15;
    int spotify_cutscene_volume = 20;
    int spotify_fade_ms = 120;
    int spotify_hold_ms = 600;
    int spotify_recovery_ms = 900;
    bool spotify_car_memory = true;
    bool spotify_double_tap = true;
    bool spotify_follow_game_radio = false;
    int spotify_parked_seconds = 0;
    int spotify_door_muffle = 35;
    bool play_outside = true;                         // keep playing from the car after getting out
    float outside_range = 35.0f;                      // metres until it fades out
    float outside_volume = 0.7f;                      // level just outside the car
    bool play_from_radios = true;                     // radios in the world (speakers, stereos) can play Custom
    float radio_range = 15.0f;                        // metres until a radio object fades out
    float radio_volume = 0.8f;                        // level right next to a radio object
    bool spatial_sound = true;                        // heard from outside: left/right, point source, muffling
    bool game_sound = true;                           // Custom is a native station of the game (real_station.cpp)
    bool separate_stations = false;                   // Every source and stations\ folder its own station
    bool show_custom = true;                          // Custom on the radio wheel (off: only with Multiple stations)
    int station_limit = fm::kMaxExtraStations;        // at most this many stations of your own on the wheel (lower only)
    float car_muffle = 0.5f;                          // 0-1, how muffled the car sounds from outside
    bool yt_auto_download = true, yt_auto_update = true;
    int  yt_cache_mb = 2048;
    int  yt_preload = 0;                              // 0 off, 1 a number of songs, 2 a size
    int  yt_preload_songs = 50, yt_preload_mb = 500;
    bool spotify = true;                              // "Spotify" source on Custom
    std::string spotify_player = "auto";              // auto | app | browser
    bool spotify_launch = true;
    bool apple_music = false;                         // "Apple Music" source on Custom
    std::string apple_music_player = "auto";          // auto | app | browser | window
    bool apple_music_launch = true;
    bool tidal = true;                                // "TIDAL" source on Custom
    bool tidal_launch = true;                         // start the TIDAL app when its source is selected
    bool media_app = false;                           // "Media app" source: any app or browser tab Windows lists (#113)
    bool double_tap_custom = true;                    // double-tap D-pad Right in a vehicle: back to your station (#117)
    std::string double_tap_station = "previous";      // where it goes: "previous" or a station's hash (hex)
    int ad_breaks = 0;                                // % chance of a game advert / news break after a song (#106)
    bool hide_uninstalled = true;                     // a source whose app is missing stays hidden (Spotify, TIDAL)
    float spotify_boost = 0.0f;                       // dB on top of Spotify's automatic level
    bool soloist_prepare_early = true, soloist_restore_volume = true;
    int soloist_game_volume = 75;
    std::string soloist_volume_mode = "limit";
    float apple_music_boost = 0.0f;                   // dB on top of Apple Music's automatic level
    float music_boost = 6.0f;                         // dB on Custom heard through the game (game_sound=1)
    bool level_songs = true;                          // even out how loud songs are (ReplayGain / measured)
    float level_target = -12.0f;                      // LUFS every song is brought to
    bool level_album = false;                         // level_mode=album: prefer album gain tags
    std::string world_genre = "any";                  // cars / world radios pick Custom: any, a genre, or none
    int world_share = 10;                             // world_genre=any: percent of picks that become Custom
    int car_share = -1, place_share = -1;             // world_genre=any: cars / places apart (-1 = world_share)
};

const char kDefaultIni[] =
    "; GTA6 Custom Radio - settings\n"
    ";\n"
    "; Controls preset: where every shortcut comes from (all key_ and pad_ lines below).\n"
    ";   custom     use the key_ / pad_ lines below (the default; the in-game menu edits these)\n"
    ";   auto       keyboard and controller together (the keyboard keys plus the xbox / dualsense\n"
    ";              buttons); the controls box shows the device you used last, switching live\n"
    ";   xbox       Xbox controller wheel controls only, for the hold D-pad Left radio wheel:\n"
    ";              tap Menu / View = next / previous song, hold them = next / previous source,\n"
    ";              hold RS (R3) = play / pause, hold X = repeat song, Y / B volume, RT / LT seek.\n"
    ";              Right thumb only: no D-pad, bumpers (stations) or A (radio on / off)\n"
    ";   dualsense  the same buttons on a DualSense / DualShock: Options / Create songs (tap) and\n"
    ";              sources (hold), hold R3 play / pause, hold Square repeat, Triangle / Circle\n"
    ";              volume, R2 / L2 seek\n"
    ";   keyboard   keyboard shortcuts only, for any keyboard (60% too): = / - songs, . / , source,\n"
    ";              P play / pause, [ repeat, 0 / 9 volume, O / U seek on the wheel; controller\n"
    ";              shortcuts unassigned\n"
    ";   Hold times: pause_hold_seconds (2), repeat_hold_seconds (2) and source_hold_seconds (4),\n"
    ";   further down.\n"
    "; With a preset, the key_ / pad_ lines are ignored and the menu can't rebind them,\n"
    "; except shuffle and Custom on/off (key_ / pad_shuffle, key_ / pad_toggle): always your own.\n"
    "; pad_repeat and key_repeat are only used with controls_preset=custom.\n"
    "controls_preset=custom\n"
    ";\n"
    "; mode = wheel      pick Custom on the radio wheel; no shortcut needed\n"
    "; mode = hotkey     assign key_toggle or pad_toggle first, then use it in a vehicle\n"
    "; mode = radio_off  Custom plays whenever the game radio is set to OFF on the radio wheel\n"
    "mode=wheel\n"
    "; wheel mode: name shown on the radio wheel\n"
    "station_name=Custom\n"
    "; 1 = Custom is a station of the game itself (car, speakers, outside: real direction, distance,\n"
    ";     walls). 0 = the plugin plays it itself (the settings marked [own player]); also used when the\n"
    ";     game version is one the native station doesn't know. Restart the game to switch.\n"
    "game_sound=1\n"
    "; extra loudness in dB for Custom through the game (game_sound=1): the game plays radio quieter\n"
    "; than the plugin's own player. A limiter keeps loud songs from distorting. 0 = none.\n"
    "music_boost=6\n"
    "; Even out how loud your songs are (local music and YouTube; Spotify does this itself): every song is\n"
    "; brought to about the same loudness, so a quiet song isn't drowned out and a loud one doesn't blast.\n"
    "; Uses a song's ReplayGain tag when it has one, otherwise measures the song once in the background\n"
    "; (the results are kept in loudness.txt). 1 = on, 0 = songs play at their own loudness.\n"
    "level_songs=1\n"
    "; loudness target (-20 to -10 LUFS): higher (e.g. -10) = louder, lower (e.g. -16) = quieter\n"
    "level_target=-12\n"
    "; track = every song on its own. album = songs with album ReplayGain tags keep their album's own\n"
    ";         loud and quiet parts (songs without album tags are leveled on their own)\n"
    "level_mode=track\n"
    "; Passing cars and radios in the world (shops, bars, parked cars) pick their station by genre.\n"
    "; any (the default) = whatever they like, world_share percent of them play Custom, with your music.\n"
    "; Or give Custom one of the game's genres: drivers and places that like it sometimes play Custom.\n"
    "; none = only you ever tune to Custom. Change the word, then restart the game.\n"
    "; A specific genre reaches more of them than its family: modern_hip_hop is picked by fans of\n"
    "; modern_hip_hop and fans of hip_hop, but hip_hop only by fans of hip_hop (the game's own rule).\n"
    ";   hip-hop:   modern_hip_hop  classic_hip_hop  latin_hip_hop (latin fans too)  grime  hip_hop\n"
    ";   pop:       eighties_pop  synth_pop  pop_rnb  pop_ballads  pop\n"
    ";   rock:      classic_rock  modern_rock  punk  surf  rock_ballads  rock\n"
    ";   dance:     club_edm  club_house  club_techno  latin_dance (latin fans too)  dance\n"
    ";   latin:     latin_pop  latin_classic_pop  latin_modern_pop (pop fans too)  mexican  latin\n"
    ";   country:   country_classic  country_modern  country\n"
    ";   reggae:    reggae_classic  reggae_modern  reggae\n"
    ";   jazz:      smooth_jazz  jazz\n"
    ";   soul:      soul  funk  motown  blues\n"
    ";   talk:      left_wing_talk  right_wing_talk  talk_radio\n"
    ";   only their own fans: metal  nu_metal  thrash_metal  club_dance  club_pop  club_latin_dance\n"
    ";              club_hiphop_classic  club_hiphop_modern  club_rock_classic  haitian  eighties\n"
    ";              ballads  classical  meditation  all\n"
    "; any  = every taste: cars and places pick Custom about world_share percent of the time, whatever\n"
    ";        they like (cars and places tuned to one fixed station are never changed). The default.\n"
    "; none = never: a car or place that lands on Custom picks another station\n"
    "; (only with game_sound=1: without it the game has nothing of yours to play on those radios)\n"
    "world_genre=any\n"
    "; with world_genre=any: percent of the stations picked for cars and places that become Custom (0-100)\n"
    "; (with separate_stations=1: shared by Custom and your stations without a world_share in their station.ini;\n"
    ";  a station.ini can also set world_genre = a genre / any / none for that station)\n"
    "world_share=10\n"
    "; with world_genre=any: a chance for cars and one for places (shops, bars, clubs), 0-100, instead of\n"
    "; world_share for each. Remove the ; to use one.\n"
    ";car_share=10\n"
    ";place_share=10\n"
    "; 1 = give Custom its own name via a text hook (0 = safe mode: the game's text is never hooked, so\n"
    "; translation mods keep working, and Custom borrows a hidden station's name)\n"
    "custom_text=1\n"
    "; wheel mode: fallback icon. 0 = legacy icon, 1-22 = use a numbered wheel station\n"
    "; (numbered in the order the game lists its stations; try a few)\n"
    "; -1 (default) = hidden Thrillbilly slot. A personal logo.png overrides the bundled CUSTOM artwork.\n"
    "station_icon=-1\n"
    "; your own logo for Custom: a picture with this name in this folder (PNG, JPG, BMP, ...; square,\n"
    "; best 256x256). Leave custom_logo empty for the game icon without artwork.\n"
    "; Add <name>-off.png (logo-off.png) to show it while Custom isn't the station that plays (VISE 0.4+).\n"
    "custom_logo=logo.png\n"
    "; silence the car's own radio while Custom is on\n"
    "mute_game_radio=1\n"
    "shuffle=1\n"
    "; 1 = after a restart, Custom carries on with the song you were on, where you left it (music folder,\n"
    "; YouTube / SoundCloud links, Plex and Subsonic; Spotify, Apple Music and TIDAL remember on their own)\n"
    "remember_position=0\n"
    "; 1 = in a vehicle, double-tap D-pad Right to turn the radio on and go back to your previous station (the\n"
    "; one of yours you were on before; remembered after a restart). One tap is still the turn signal.\n"
    "double_tap_custom=1\n"
    "; Chance (0-100 %) of a break after a song: one of the game's real adverts or a news bulletin, while Custom\n"
    "; plays through the game in your car (game_sound=1). 0 = never.\n"
    "ad_breaks=0\n"
    "; 1 = on a VISE that can't show pictures on the wheel, put your logo in through the game's file reads.\n"
    "; It can freeze loading on newer runners (Larp City 1.3.1, vodka 1.8). 0 = keep a station's logo there.\n"
    "logo_hook=0\n"
    "; Repeat: hold R3 on the radio wheel (pad_wheel_hold_repeat) to play the song again when it ends,\n"
    "; repeat_count times (0-99; 0 = until you repeat again or change the song). Every source but live streams.\n"
    "; Controller presets repeat on a held X / Square, the keyboard preset on [\n"
    "repeat_count=1\n"
    "; Radio clock: 1 = Custom keeps \"playing\" while you're away (another station, radio off, out of\n"
    "; range); when you come back you hear where it got to, like the game's stations. 0 = it waits.\n"
    "radio_clock=1\n"
    "volume=90\n"
    "pause_when_unfocused=0\n"
    "; wheel mode: 1 = show the song title and artist on the radio wheel's own song lines\n"
    "; (the smaller text under the station name), like the game's stations. Needs custom_text=1.\n"
    "song_lines=1\n"
    "; wheel mode: 1 = also put the song in Custom's name on the wheel (see wheel_text).\n"
    "; Needs custom_text=1.\n"
    "show_song=1\n"
    "; Custom's name on the wheel while a song plays. {station} = station_name,\n"
    "; {title} / {artist} = from the file's tags, {song} = Artist - Title. ~n~ = new line.\n"
    "; With song_lines=0, try wheel_text=\"{station} | {song}\" or \"{station}~n~{title}~n~{artist}\"\n"
    "wheel_text=\"{station}\"\n"
    "; longest title / artist / song on the wheel, 1-128 characters (0 = no limit)\n"
    "song_max_chars=40\n"
    ";\n"
    "; Keyboard: F1-F12, PGUP, PGDN, HOME, END, INSERT, DELETE, PAUSE, NUMPLUS, NUMMINUS,\n"
    "; a letter/digit, [ ] - = , or a hex virtual-key code. Leave empty to disable.\n"
    "key_toggle=\n"
    "key_pause=PAUSE\n"
    "key_next_track=END\n"
    "key_prev_track=HOME\n"
    "key_vol_up==\n"
    "key_vol_down=-\n"
    ";\n"
    "; Controller (XInput): RB LB A B X Y UP DOWN LEFT RIGHT BACK START LS RS joined with +\n"
"; (toggle is only needed in hotkey mode, e.g. pad_toggle=LB+B)\n"
    "pad_toggle=\n"
    "pad_pause=\n"
    "pad_next_track=\n"
    "pad_prev_track=\n"
    "; volume / shuffle on the controller (empty = not bound), e.g. LB+RIGHT\n"
    "pad_vol_up=\n"
    "pad_vol_down=\n"
    "pad_shuffle=\n"
    "pad_repeat=\n"
    "; Custom radio wheel or speaker screen: R2 / RT = fast-forward, L2 / LT = rewind.\n"
    "; light press = one second; full press = scrub_step_seconds (1-20 seconds)\n"
    "scrub_step_seconds=5\n"
    "; On the Custom wheel or speaker screen, hold O to seek forward or U to rewind. Leave a binding empty to disable it.\n"
    "key_scrub_fwd=O\n"
    "key_scrub_back=U\n"
    "key_shuffle=\n"
    "key_repeat=\n"
    ";\n"
    "; progress bar under the song title/artist while the radio wheel is open, with the\n"
    "; position on the left and the song length on the right. Position/size are fractions of\n"
    "; the game window (0.5 = middle); bar_text = height of the times.\n"
    "song_bar=1\n"
    "bar_x=0.4350\n"
    "bar_y=0.2850\n"
    "bar_width=0.1220\n"
    "bar_height=0.0055\n"
    "bar_text=0.0250\n"
    "; RRGGBB or RRGGBBAA\n"
    "bar_color=FD8AB4\n"
    ";\n"
    "; lyrics: the current synced line at the bottom of the screen (needs internet; lyrics from lrclib.net).\n"
    "; x = 0.5 centres the line; y and size are fractions of the window height. color / bg: RRGGBB or\n"
    "; RRGGBBAA (bg alpha 00 = no background). italic / weight: slanted text and its thickness (100-900).\n"
    "; font: a font face name; empty uses Segoe UI for Latin text and Microsoft YaHei UI for other scripts.\n"
    "; note: the music note before the line. track: show 'Title|Artist: ' before it (limits in characters).\n"
    "; offset_ms: positive shows the lyrics later. max_chars: cut longer lines (0 = no limit).\n"
    "; Remove the ; before an option below to change it (restart the game after editing).\n"
    "lyrics=0\n"
    ";lyrics_note=1\n"
    ";lyrics_track=0\n"
    ";lyrics_title_chars=20\n"
    ";lyrics_artist_chars=16\n"
    ";lyrics_x=0.50\n"
    ";lyrics_y=0.94\n"
    ";lyrics_size=0.021\n"
    ";lyrics_color=FFD9A0\n"
    ";lyrics_bg=00000000\n"
    ";lyrics_shadow=1\n"
    ";lyrics_italic=1\n"
    ";lyrics_weight=400\n"
    ";lyrics_max_chars=90\n"
    ";lyrics_offset_ms=0\n"
    ";lyrics_font=\n"
    ";\n"
    "; cover_art: the playing song's cover picture on the \"Now playing\" card, when the song has one.\n"
    "; Local songs: cover.jpg / folder.png next to the song, or the cover in the file's own tags.\n"
    "; Streaming apps: the picture the player publishes to Windows' media controls. 0 = text only.\n"
    "cover_art=1\n"
    ";\n"
    "; volume on the radio wheel: while the wheel is open, the configured buttons change the volume of the\n"
    "; station playing (Custom's own volume, or the game radio's). A vertical bar under the song\n"
    "; bar stays on the open wheel for vol_bar_seconds (0-10), then fades over 0.5 s.\n"
    "wheel_volume=1\n"
    "; 1 = show the controller controls in the bottom-left corner while the radio wheel is open\n"
    "show_controls=1\n"
    "; button names on screen: auto (from the controller in use), playstation or xbox\n"
    "button_names=auto\n"
    "pad_wheel_vol_up=Y\n"
    "pad_wheel_vol_down=B\n"
    "; Custom songs on the wheel or speaker screen; do not include the wheel opener in the binding\n"
    "pad_wheel_next_track=UP\n"
    "pad_wheel_prev_track=DOWN\n"
    "; Wheel volume step in percentage points (1-10).\n"
    "volume_step=5\n"
    "; game stations' volume, 0-100 (saved automatically when adjusted on the wheel)\n"
    "game_radio_volume=100\n"
    "vol_bar_height=0.085\n"
    "vol_bar_seconds=2\n"
    ";\n"
    "; \"Now playing\" card with the song and its artist, bottom left above the vehicle's name.\n"
    "; now_playing: 1 = when you skip to the next or previous song, turn the car radio on,\n"
    "; switch stations (any station) or switch Custom's music source, 2 = also every new song on\n"
    "; Custom, 0 = off. now_playing_seconds sets the duration (0.5-10 s).\n"
    "; now_playing_x / now_playing_y = its left edge / bottom edge, fractions of the game window.\n"
    "now_playing=1\n"
    "now_playing_seconds=4\n"
    "now_playing_x=0.0165\n"
    "now_playing_y=0.695\n"
    ";\n"
    "; Spotify desktop in wheel mode supports these controls with game audio and Direct.\n"
    "; Set the parked-car range in metres (5-100) and starting level (0-1).\n"
    "spotify_auto_car=0\nspotify_keep_pause=0\nspotify_exit_y=1\n"
    "spotify_dialogue_volume=25\n"
    "spotify_call_volume=15\n"
    "spotify_cutscene_volume=20\n"
    "spotify_fade_ms=120\n"
    "spotify_hold_ms=600\n"
    "spotify_recovery_ms=900\n"
    "spotify_car_memory=1\n"
    "spotify_double_tap=1\n"
    "spotify_follow_game_radio=0\n"
    "; Parked time after exit, in seconds. 0 disables the timer. 60 is one minute.\n"
    "spotify_parked_seconds=0\n"
    "spotify_door_muffle=35\n"
    "play_outside_car=1\n"
    "outside_range=35\n"
    "outside_volume=0.7\n"
    "; how muffled the car sounds from outside, 0 (clear) - 1 (very)\n"
    "car_muffle=0.5\n"
    ";\n"
    "; radios in the world (portable speakers, stereos): tune one to Custom and it plays your music\n"
    "; from where it stands (range 5-100 metres; level right next to it, 0-1)\n"
    "play_from_radios=1\n"
    "radio_range=15\n"
    "radio_volume=0.8\n"
    "; sound heard from outside comes from its direction (left/right from the camera), is a single\n"
    "; point instead of the song's stereo, and gets muffled behind you, far away and through the car\n"
    "spatial_sound=1\n"
    ";\n"
    "; YouTube / YouTube Music / SoundCloud: put links in youtube.txt (one per line).\n"
    "; Each link becomes a music source on Custom, after Local Music; switch with the source buttons.\n"
    "; The first time, the mod downloads the tools it needs (yt-dlp, deno, ffmpeg; about 150 MB)\n"
    "; into the tools folder. 0 = don't download them (put yt-dlp.exe, deno.exe and ffmpeg.exe there yourself)\n"
    "youtube_auto_download=1\n"
    "; 1 = update yt-dlp at each start (YouTube changes often; an old yt-dlp stops working)\n"
    "youtube_auto_update=1\n"
    "; YouTube cache in MiB (0 = off). Check free disk space before exceeding 16384 MiB (16 GiB).\n"
    "youtube_cache_mb=2048\n"
    "; Preload: when a YouTube source starts playing, save many of its upcoming songs first, then go\n"
    "; back to saving the next few. off | songs (youtube_preload_songs songs) | size (youtube_preload_mb\n"
    "; MiB, never more than the cache). Saved songs count. Runs once per source each game session.\n"
    "youtube_preload=off\n"
    "youtube_preload_songs=50\n"
    "youtube_preload_mb=500\n"
    "; switch music source on Custom: use the source button shown in the controls box,\n"
    "; or these buttons / keys at any time\n"
    "pad_wheel_source=X\n"
    "; Hold on the open wheel or speaker screen (empty = not bound): play / pause, next / previous\n"
    "; source. A hold button can also be a wheel song button: a tap then skips the song when you let\n"
    "; go, and holding switches the source instead (e.g. pad_wheel_hold_next_source=START with\n"
    "; pad_wheel_next_track=START). Hold times in seconds, 0-10 (0 = on press).\n"
    "pad_wheel_pause=\n"
    "pad_wheel_hold_next_source=\n"
    "pad_wheel_hold_prev_source=\n"
    "; hold on the open wheel to repeat the song playing (hold again to stop) for repeat_hold_seconds.\n"
    "; On pad_wheel_pause's button, a press shorter than repeat_hold_seconds plays / pauses and the\n"
    "; full hold repeats; pause_hold_seconds is for a play / pause button of its own.\n"
    "pad_wheel_hold_repeat=RS\n"
    "pause_hold_seconds=2\n"
    "repeat_hold_seconds=2\n"
    "source_hold_seconds=4\n"
    "pad_next_source=\n"
    "pad_prev_source=\n"
    "key_next_source=PGDN\n"
    "key_prev_source=PGUP\n"
    ";\n"
    "; Spotify: a \"Spotify\" music source on Custom that steers the Spotify app or the web player\n"
    "; (play / pause, next, previous, scrubbing, song info, volume) through Windows' media controls.\n"
    "; No login or Premium needed. spotify_player: auto (app first, else a browser), app, or browser\n"
    "spotify=1\n"
    "spotify_player=auto\n"
    "; 1 = start the Spotify app when you pick the Spotify source and no player is open\n"
    "spotify_launch=1\n"
    ";\n"
    "; Apple Music: an \"Apple Music\" source that steers the Apple Music app or the web player\n"
    "; (music.apple.com) the same way. apple_music_player: auto (app first, else a browser), app, browser, or window (reads the\n"
    "; app's own window instead of Windows' media controls)\n"
    "apple_music=0\n"
    "apple_music_player=auto\n"
    "; 1 = start the Apple Music app when you pick the source and no player is open\n"
    "apple_music_launch=1\n"
    "; apple_music_boost: extra loudness in dB when Apple Music plays through the game\n"
    "apple_music_boost=0\n"
    ";\n"
    "; TIDAL: a \"TIDAL\" source that steers the TIDAL app the same way (no web player).\n"
    "; TIDAL's audio plays through the game like Spotify's (recorded from the app).\n"
    "tidal=1\n"
    "; 1 = start the TIDAL app when you pick the TIDAL source and no player is open\n"
    "tidal_launch=1\n"
    "; 1 = a \"Media app\" source: whatever app or browser tab is playing in Windows' media controls ([untitled],\n"
    "; YouTube Music or Deezer in a browser, a music player, ...) plays through the game, steered like Spotify.\n"
    "media_app=0\n"
    ";\n"
    "; hide_uninstalled: 1 = a streaming source only appears when its app is installed on this PC\n"
    "; (Spotify and TIDAL are checked; Apple Music is not). 0 = show every source you enabled.\n"
    "hide_uninstalled=1\n"
    ";\n"
    "; With the Spotify app and game_sound=1, Spotify is heard through the game like your music (the app\n"
    "; itself is turned almost silent meanwhile) and brought to a normal music level automatically.\n"
    "; spotify_boost: extra loudness in dB on top of that (e.g. 3 = louder, -3 = quieter)\n"
    "spotify_boost=0\n"
    "; Spotifast with local Soloist on Vodka. Prepare early starts with the game.\n"
    "soloist_prepare_early=1\n"
    "; limit only lowers. fixed can raise. unmanaged leaves the app alone.\n"
    "soloist_volume_mode=limit\n"
    "; Start low. High levels can distort sound and damage hearing.\n"
    "; 75% is a quality reference for one setup. No percentage guarantees safe listening.\n"
    "soloist_game_volume=75\n"
    "; Restore only an unchanged paused local player on exit.\n"
    "soloist_restore_volume=1\n";

std::string trim(std::string s)
{
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    const size_t b = s.find_last_not_of(" \t\r\n");
    s = s.substr(a, b - a + 1);
    const size_t c = s.find(" ;");
    if (c != std::string::npos) s = trim(s.substr(0, c));
    return s;
}

std::string upper(std::string s)
{
    for (auto& c : s) c = (char)toupper((unsigned char)c);
    return s;
}

int parse_key(std::string v)
{
    v = upper(trim(v));
    if (v.empty()) return 0;
    if (v.rfind("0X", 0) == 0) return (int)strtol(v.c_str(), nullptr, 16);
    if (v[0] == 'F' && v.size() >= 2 && isdigit((unsigned char)v[1])) {
        const int n = atoi(v.c_str() + 1);
        if (n >= 1 && n <= 24) return VK_F1 + n - 1;
    }
    return fm::menu::key_code(v);
}

WORD parse_pad(std::string v)
{
    v = upper(trim(v));
    WORD bits = 0;
    size_t pos = 0;
    while (pos <= v.size()) {
        size_t e = v.find('+', pos);
        if (e == std::string::npos) e = v.size();
        const std::string t = trim(v.substr(pos, e - pos));
        pos = e + 1;
        struct { const char* n; WORD b; } names[] = {
            {"RB", XINPUT_GAMEPAD_RIGHT_SHOULDER}, {"LB", XINPUT_GAMEPAD_LEFT_SHOULDER},
            {"A", XINPUT_GAMEPAD_A}, {"B", XINPUT_GAMEPAD_B}, {"X", XINPUT_GAMEPAD_X}, {"Y", XINPUT_GAMEPAD_Y},
            {"UP", XINPUT_GAMEPAD_DPAD_UP}, {"DOWN", XINPUT_GAMEPAD_DPAD_DOWN},
            {"LEFT", XINPUT_GAMEPAD_DPAD_LEFT}, {"RIGHT", XINPUT_GAMEPAD_DPAD_RIGHT},
            {"BACK", XINPUT_GAMEPAD_BACK}, {"START", XINPUT_GAMEPAD_START},
            {"LS", XINPUT_GAMEPAD_LEFT_THUMB}, {"RS", XINPUT_GAMEPAD_RIGHT_THUMB},
            // PlayStation names for the same buttons
            {"CROSS", XINPUT_GAMEPAD_A}, {"CIRCLE", XINPUT_GAMEPAD_B}, {"SQUARE", XINPUT_GAMEPAD_X},
            {"TRIANGLE", XINPUT_GAMEPAD_Y}, {"L1", XINPUT_GAMEPAD_LEFT_SHOULDER}, {"R1", XINPUT_GAMEPAD_RIGHT_SHOULDER},
            {"CREATE", XINPUT_GAMEPAD_BACK}, {"SHARE", XINPUT_GAMEPAD_BACK}, {"OPTIONS", XINPUT_GAMEPAD_START},
            {"L3", XINPUT_GAMEPAD_LEFT_THUMB}, {"R3", XINPUT_GAMEPAD_RIGHT_THUMB},
        };
        for (auto& n : names)
            if (t == n.n) bits |= n.b;
    }
    return bits;
}

bool read_text(const std::wstring& path, std::string& out)
{
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return false;
    char buf[4096];
    size_t r;
    out.clear();
    while ((r = fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, r);
    fclose(f);
    if (out.size() >= 3 && (unsigned char)out[0] == 0xEF && (unsigned char)out[1] == 0xBB && (unsigned char)out[2] == 0xBF)
        out.erase(0, 3);
    return true;
}

void write_text_if_missing(const std::wstring& path, const char* text)
{
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return;
    if (FILE* f = _wfopen(path.c_str(), L"wb")) {
        fputs(text, f);
        fclose(f);
    }
}

template <typename F>
void for_each_line(const std::string& text, F&& fn)
{
    size_t pos = 0;
    while (pos < text.size()) {
        size_t e = text.find('\n', pos);
        if (e == std::string::npos) e = text.size();
        std::string line = text.substr(pos, e - pos);
        pos = e + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        fn(line);
    }
}

// Appends settings that a newer plugin version knows about but the user's radio.ini lacks,
// with their default values, so the file never has to be deleted after an update.
void add_missing_ini_keys(const std::wstring& path)
{
    std::string have;
    if (!read_text(path, have)) return;
    const auto existing = fm::menu::values(have);
    std::string add, notes;   // notes: the comment lines right above a setting, added with it
    for_each_line(kDefaultIni, [&](const std::string& raw) {
        const std::string line = trim(raw);
        if (line.empty()) return;
        // A bare ";" separates blocks: drop what came before, such as the file's title line.
        if (line == ";") { notes.clear(); return; }
        if (line[0] == ';') { notes += raw + "\n"; return; }
        const size_t eq = line.find('=');
        if (eq == std::string::npos) { notes.clear(); return; }
        const auto parsed = fm::menu::values(raw);
        const auto key = parsed.empty() ? std::string{} : parsed.begin()->first;
        if (!key.empty() && !existing.count(key)) add += notes + raw + "\n";
        notes.clear();
    });
    if (add.empty()) return;
    if (FILE* f = _wfopen(path.c_str(), L"ab")) {
        if (!have.empty() && have.back() != '\n') fputs("\n", f);
        fputs("; --- added by a GTA6 Custom Radio update ---\n", f);
        fputs(add.c_str(), f);
        fclose(f);
    }
}

// Use the same bounds for legacy INI values, exact edits and native sliders.
template<class T>
T bounded_setting(const char* name, const std::string& text, T fallback)
{
    const auto* spec = fm::menu::field(name);
    char* end = nullptr;
    const double value = std::strtod(text.c_str(), &end);
    if (!spec || end == text.c_str() || !std::isfinite(value)) return fallback;
    return static_cast<T>(std::clamp(value, spec->low, spec->high));
}

// key_* / pad_* bindings, from the INI lines or from controls_preset. True when k is one of them.
bool parse_binding(Config& c, const std::string& k, const std::string& v)
{
    if (k == "KEY_TOGGLE") { c.key_toggle = parse_key(v); return true; }
    if (k == "KEY_NEXT" || k == "KEY_NEXT_SOURCE") { c.key_next = parse_key(v); return true; }
    if (k == "KEY_PREV" || k == "KEY_PREV_SOURCE") { c.key_prev = parse_key(v); return true; }
    if (k == "KEY_PAUSE") { c.key_pause = parse_key(v); return true; }
    if (k == "KEY_NEXT_TRACK" || k == "KEY_SKIP") { c.key_next_track = parse_key(v); return true; }
    if (k == "KEY_PREV_TRACK") { c.key_prev_track = parse_key(v); return true; }
    if (k == "KEY_VOL_UP") { c.key_vol_up = parse_key(v); return true; }
    if (k == "KEY_VOL_DOWN") { c.key_vol_down = parse_key(v); return true; }
    if (k == "PAD_TOGGLE") { c.pad_toggle = parse_pad(v); return true; }
    if (k == "PAD_NEXT" || k == "PAD_NEXT_SOURCE") { c.pad_next = parse_pad(v); return true; }
    if (k == "PAD_PREV" || k == "PAD_PREV_SOURCE") { c.pad_prev = parse_pad(v); return true; }
    if (k == "PAD_WHEEL_SOURCE") { c.pad_wheel_source = parse_pad(v); return true; }
    if (k == "PAD_WHEEL_NEXT_TRACK") { c.pad_wheel_next_track = parse_pad(v); return true; }
    if (k == "PAD_WHEEL_PREV_TRACK") { c.pad_wheel_prev_track = parse_pad(v); return true; }
    if (k == "PAD_PAUSE") { c.pad_pause = parse_pad(v); return true; }
    if (k == "PAD_NEXT_TRACK" || k == "PAD_SKIP") { c.pad_next_track = parse_pad(v); return true; }
    if (k == "PAD_PREV_TRACK") { c.pad_prev_track = parse_pad(v); return true; }
    if (k == "PAD_VOL_UP") { c.pad_vol_up = parse_pad(v); return true; }
    if (k == "PAD_VOL_DOWN") { c.pad_vol_down = parse_pad(v); return true; }
    if (k == "PAD_SHUFFLE") { c.pad_shuffle = parse_pad(v); return true; }
    if (k == "PAD_REPEAT") { c.pad_repeat = parse_pad(v); return true; }
    if (k == "KEY_SCRUB_FWD") { c.key_scrub_fwd = parse_key(v); return true; }
    if (k == "KEY_SCRUB_BACK") { c.key_scrub_back = parse_key(v); return true; }
    if (k == "KEY_SHUFFLE") { c.key_shuffle = parse_key(v); return true; }
    if (k == "KEY_REPEAT") { c.key_repeat = parse_key(v); return true; }
    if (k == "PAD_WHEEL_VOL_UP") { c.pad_wheel_vol_up = parse_pad(v); return true; }
    if (k == "PAD_WHEEL_VOL_DOWN") { c.pad_wheel_vol_down = parse_pad(v); return true; }
    if (k == "PAD_WHEEL_PAUSE") { c.pad_wheel_pause = parse_pad(v); return true; }
    if (k == "PAD_WHEEL_HOLD_NEXT_SOURCE") { c.pad_wheel_hold_next_source = parse_pad(v); return true; }
    if (k == "PAD_WHEEL_HOLD_PREV_SOURCE") { c.pad_wheel_hold_prev_source = parse_pad(v); return true; }
    if (k == "PAD_WHEEL_HOLD_REPEAT") { c.pad_wheel_hold_repeat = parse_pad(v); return true; }
    return false;
}

Config parse_config(const std::string& text)
{
    // Menu saves retain a UTF-8 BOM on disk. Parse the same first key as read_text().
    Config c;
    const fm::menu::ControlsPreset* preset = nullptr;   // last controls_preset line wins
    bool first = true;
    for_each_line(text, [&](const std::string& raw) {
        const std::string line = trim(first && raw.starts_with("\xef\xbb\xbf") ? raw.substr(3) : raw);
        first = false;
        if (line.empty() || line[0] == ';' || line[0] == '#') return;
        const size_t eq = line.find('=');
        if (eq == std::string::npos) return;
        const std::string k = upper(trim(line.substr(0, eq)));
        const std::string v = trim(line.substr(eq + 1));
        if (parse_binding(c, k, v)) return;
        if (k == "CONTROLS_PRESET") preset = fm::menu::controls_preset(v);
        else if (k == "MODE") {
            c.radio_off_mode = upper(v) == "RADIO_OFF";
            c.wheel_mode = upper(v) == "WHEEL";
        }
        else if (k == "STATION_NAME") c.station_name = v;
        else if (k == "CUSTOM_TEXT") c.custom_text = atoi(v.c_str()) != 0;
        else if (k == "STATION_ICON") c.station_icon = atoi(v.c_str());
        else if (k == "CUSTOM_LOGO") c.custom_logo = v;
        else if (k == "MUTE_GAME_RADIO") c.mute_game_radio = atoi(v.c_str()) != 0;
        else if (k == "SHUFFLE") c.shuffle = atoi(v.c_str()) != 0;
        else if (k == "REMEMBER_POSITION") c.remember_position = atoi(v.c_str()) != 0;
        else if (k == "LOGO_HOOK") c.logo_hook = atoi(v.c_str()) != 0;
        else if (k == "REPEAT_COUNT") c.repeat_count = std::clamp(atoi(v.c_str()), 0, 99);
        else if (k == "RADIO_CLOCK") c.radio_clock = atoi(v.c_str()) != 0;
        else if (k == "VOLUME") c.volume = atoi(v.c_str());
        else if (k == "START_STATION") c.start_station = atoi(v.c_str());
        else if (k == "PAUSE_WHEN_UNFOCUSED") c.pause_unfocused = atoi(v.c_str()) != 0;
        else if (k == "EXIT_GAME_MENU") c.exit_game_menu = trim(v) == "1";
        else if (k == "SHOW_SONG") c.show_song = atoi(v.c_str()) != 0;
        else if (k == "SONG_LINES") c.song_lines = atoi(v.c_str()) != 0;
        else if (k == "WHEEL_TEXT")
            c.wheel_text = v.size() >= 2 && v.front() == '"' && v.back() == '"' ? v.substr(1, v.size() - 2) : v;
        else if (k == "SONG_MAX_CHARS") c.song_max_chars = bounded_setting("song_max_chars", v, c.song_max_chars);
        else if (k == "SPOTIFY") c.spotify = atoi(v.c_str()) != 0;
        else if (k == "SPOTIFY_PLAYER") { c.spotify_player = v; for (auto& ch : c.spotify_player) ch = (char)tolower((unsigned char)ch); }
        else if (k == "SPOTIFY_LAUNCH") c.spotify_launch = atoi(v.c_str()) != 0;
        else if (k == "APPLE_MUSIC") c.apple_music = atoi(v.c_str()) != 0;
        else if (k == "APPLE_MUSIC_PLAYER") { c.apple_music_player = v; for (auto& ch : c.apple_music_player) ch = (char)tolower((unsigned char)ch); }
        else if (k == "MUSIC_BOOST") c.music_boost = (float)atof(v.c_str());
        else if (k == "LEVEL_SONGS") c.level_songs = atoi(v.c_str()) != 0;
        else if (k == "LEVEL_TARGET") c.level_target = bounded_setting("level_target", v, c.level_target);
        else if (k == "LEVEL_MODE") c.level_album = upper(v) == "ALBUM";
        else if (k == "WORLD_GENRE") c.world_genre = v;
        else if (k == "WORLD_SHARE") c.world_share = atoi(v.c_str());
        else if (k == "CAR_SHARE") c.car_share = v.empty() ? -1 : atoi(v.c_str());
        else if (k == "PLACE_SHARE") c.place_share = v.empty() ? -1 : atoi(v.c_str());
        else if (k == "SPOTIFY_BOOST") c.spotify_boost = (float)atof(v.c_str());
        else if (k == "SOLOIST_PREPARE_EARLY") c.soloist_prepare_early = v == "1";
        else if (k == "SOLOIST_RESTORE_VOLUME") c.soloist_restore_volume = v == "1";
        else if (k == "SOLOIST_GAME_VOLUME") c.soloist_game_volume = bounded_setting("soloist_game_volume",v,c.soloist_game_volume);
        else if (k == "SOLOIST_VOLUME_MODE") {
            c.soloist_volume_mode = v;
            for(auto &ch:c.soloist_volume_mode) ch = (char)tolower((unsigned char)ch);
        }
        else if (k == "APPLE_MUSIC_BOOST") c.apple_music_boost = (float)atof(v.c_str());
        else if (k == "APPLE_MUSIC_LAUNCH") c.apple_music_launch = atoi(v.c_str()) != 0;
        else if (k == "TIDAL") c.tidal = atoi(v.c_str()) != 0;
        else if (k == "TIDAL_LAUNCH") c.tidal_launch = atoi(v.c_str()) != 0;
        else if (k == "MEDIA_APP") c.media_app = atoi(v.c_str()) != 0;
        else if (k == "DOUBLE_TAP_CUSTOM") c.double_tap_custom = atoi(v.c_str()) != 0;
        else if (k == "DOUBLE_TAP_STATION") c.double_tap_station = v;
        else if (k == "AD_BREAKS") c.ad_breaks = std::clamp(atoi(v.c_str()), 0, 100);
        else if (k == "HIDE_UNINSTALLED") c.hide_uninstalled = atoi(v.c_str()) != 0;
        else if (k == "YOUTUBE_AUTO_DOWNLOAD") c.yt_auto_download = atoi(v.c_str()) != 0;
        else if (k == "YOUTUBE_AUTO_UPDATE") c.yt_auto_update = atoi(v.c_str()) != 0;
        else if (k == "YOUTUBE_CACHE_MB") c.yt_cache_mb = atoi(v.c_str());
        else if (k == "YOUTUBE_PRELOAD") c.yt_preload = upper(v) == "SONGS" ? 1 : upper(v) == "SIZE" ? 2 : 0;
        else if (k == "YOUTUBE_PRELOAD_SONGS") c.yt_preload_songs = std::clamp(atoi(v.c_str()), 1, 1000);
        else if (k == "YOUTUBE_PRELOAD_MB") c.yt_preload_mb = std::clamp(atoi(v.c_str()), 50, 1000000);
        else if (k == "SCRUB_STEP_SECONDS") c.scrub_step = std::clamp(atoi(v.c_str()), 1, fm::menu::max_seek_step_seconds);
        else if (k == "SONG_BAR") c.song_bar = atoi(v.c_str()) != 0;
        else if (k == "BAR_X") c.bar_x = (float)atof(v.c_str());
        else if (k == "BAR_Y") c.bar_y = (float)atof(v.c_str());
        else if (k == "SPEAKER_BAR_X") c.speaker_bar_x = (float)atof(v.c_str());
        else if (k == "SPEAKER_BAR_Y") c.speaker_bar_y = (float)atof(v.c_str());
        else if (k == "BAR_WIDTH") c.bar_w = (float)atof(v.c_str());
        else if (k == "BAR_HEIGHT") c.bar_h = (float)atof(v.c_str());
        else if (k == "BAR_TEXT") c.bar_text = (float)atof(v.c_str());
        else if (k == "WHEEL_VOLUME") c.wheel_volume = atoi(v.c_str()) != 0;
        else if (k == "SHOW_CONTROLS") c.show_controls = atoi(v.c_str()) != 0;
        else if (k == "BUTTON_NAMES") {
            const std::string u = upper(trim(v));
            c.button_names = u == "PLAYSTATION" || u == "PS" ? 1 : u == "XBOX" ? 2 : 0;
        }
        else if (k == "PAUSE_HOLD_SECONDS") c.pause_hold_seconds = bounded_setting("pause_hold_seconds", v, c.pause_hold_seconds);
        else if (k == "REPEAT_HOLD_SECONDS") c.repeat_hold_seconds = bounded_setting("repeat_hold_seconds", v, c.repeat_hold_seconds);
        else if (k == "SOURCE_HOLD_SECONDS") c.source_hold_seconds = bounded_setting("source_hold_seconds", v, c.source_hold_seconds);
        else if (k == "VOLUME_STEP") c.volume_step = std::clamp(atoi(v.c_str()), 1, fm::menu::max_wheel_volume_step);
        else if (k == "GAME_RADIO_VOLUME") c.game_radio_volume = std::clamp(atoi(v.c_str()), 0, 100);
        else if (k == "VOL_BAR_HEIGHT") c.vol_bar_height = (float)atof(v.c_str());
        else if (k == "VOL_BAR_SECONDS") c.vol_bar_seconds = bounded_setting("vol_bar_seconds", v, c.vol_bar_seconds);
        else if (k == "NOW_PLAYING") c.now_playing = std::clamp(atoi(v.c_str()), 0, 2);
        else if (k == "NOW_PLAYING_SECONDS") c.now_playing_seconds = bounded_setting("now_playing_seconds", v, c.now_playing_seconds);
        else if (k == "NOW_PLAYING_X") c.now_playing_x = (float)atof(v.c_str());
        else if (k == "NOW_PLAYING_Y") c.now_playing_y = (float)atof(v.c_str());
        else if (k == "MEDIA_SLIDER") c.media_slider = atoi(v.c_str());
        else if (k == "SPOTIFY_AUTO_CAR") c.spotify_auto_car = atoi(v.c_str()) != 0;
        else if (k == "SPOTIFY_DIALOGUE_VOLUME") c.spotify_dialogue_volume = std::clamp(atoi(v.c_str()), 0, 100);
        else if (k == "SPOTIFY_CALL_VOLUME") c.spotify_call_volume = std::clamp(atoi(v.c_str()), 0, 100);
        else if (k == "SPOTIFY_CUTSCENE_VOLUME") c.spotify_cutscene_volume = std::clamp(atoi(v.c_str()), 0, 100);
        else if (k == "SPOTIFY_FADE_MS") c.spotify_fade_ms = std::clamp(atoi(v.c_str()), 40, 500);
        else if (k == "SPOTIFY_HOLD_MS") c.spotify_hold_ms = std::clamp(atoi(v.c_str()), 0, 2000);
        else if (k == "SPOTIFY_RECOVERY_MS") c.spotify_recovery_ms = std::clamp(atoi(v.c_str()), 100, 3000);
        else if (k == "SPOTIFY_CAR_MEMORY") c.spotify_car_memory = atoi(v.c_str()) != 0;
        else if (k == "SPOTIFY_DOUBLE_TAP") c.spotify_double_tap = atoi(v.c_str()) != 0;
        else if (k == "SPOTIFY_FOLLOW_GAME_RADIO") c.spotify_follow_game_radio = atoi(v.c_str()) != 0;
        else if (k == "SPOTIFY_PARKED_SECONDS") c.spotify_parked_seconds = bounded_setting("spotify_parked_seconds", v, c.spotify_parked_seconds);
        else if (k == "SPOTIFY_DOOR_MUFFLE") c.spotify_door_muffle = std::clamp(atoi(v.c_str()), 0, 80);
        else if (k == "SPOTIFY_KEEP_PAUSE") c.spotify_keep_pause = atoi(v.c_str()) != 0;
        else if (k == "SPOTIFY_EXIT_Y") c.spotify_exit_y = atoi(v.c_str()) != 0;
        else if (k == "PLAY_OUTSIDE_CAR") c.play_outside = atoi(v.c_str()) != 0;
        else if (k == "OUTSIDE_RANGE") c.outside_range = bounded_setting("outside_range", v, c.outside_range);
        else if (k == "OUTSIDE_VOLUME") c.outside_volume = bounded_setting("outside_volume", v, c.outside_volume);
        else if (k == "GAME_SOUND") c.game_sound = atoi(v.c_str()) != 0;
        else if (k == "SEPARATE_STATIONS") c.separate_stations = atoi(v.c_str()) != 0;
        else if (k == "SHOW_CUSTOM") c.show_custom = atoi(v.c_str()) != 0;
        else if (k == "STATION_LIMIT") c.station_limit = std::clamp(atoi(v.c_str()), 0, (int)fm::kMaxExtraStations);
        else if (k == "PLAY_FROM_RADIOS") c.play_from_radios = atoi(v.c_str()) != 0;
        else if (k == "RADIO_RANGE") c.radio_range = bounded_setting("radio_range", v, c.radio_range);
        else if (k == "RADIO_VOLUME") c.radio_volume = (float)atof(v.c_str());
        else if (k == "SPATIAL_SOUND") c.spatial_sound = atoi(v.c_str()) != 0;
        else if (k == "CAR_MUFFLE") c.car_muffle = (float)atof(v.c_str());
        else if (k == "BAR_COLOR") {
            std::string h = v;
            if (!h.empty() && h[0] == '#') h.erase(0, 1);
            uint32_t col = (uint32_t)strtoul(h.c_str(), nullptr, 16);
            if (h.size() <= 6) col = (col << 8) | 0xFF;
            c.bar_color = col;
        }
        else if (k == "LYRICS") c.lyrics = atoi(v.c_str()) != 0;
        else if (k == "LYRICS_NOTE") c.lyrics_note = atoi(v.c_str()) != 0;
        else if (k == "LYRICS_TRACK") c.lyrics_track = atoi(v.c_str()) != 0;
        else if (k == "LYRICS_TITLE_CHARS") c.lyrics_title_chars = std::clamp(atoi(v.c_str()), 0, 200);
        else if (k == "LYRICS_ARTIST_CHARS") c.lyrics_artist_chars = std::clamp(atoi(v.c_str()), 0, 200);
        else if (k == "LYRICS_X") c.lyrics_x = (float)atof(v.c_str());
        else if (k == "LYRICS_Y") c.lyrics_y = (float)atof(v.c_str());
        else if (k == "LYRICS_SIZE") c.lyrics_size = (float)atof(v.c_str());
        else if (k == "LYRICS_COLOR" || k == "LYRICS_BG") {
            std::string h = v;
            if (!h.empty() && h[0] == '#') h.erase(0, 1);
            uint32_t col = (uint32_t)strtoul(h.c_str(), nullptr, 16);
            if (h.size() <= 6) col = (col << 8) | 0xFF;
            if (k == "LYRICS_COLOR") c.lyrics_color = col;
            else c.lyrics_bg = col;
        }
        else if (k == "LYRICS_SHADOW") c.lyrics_shadow = atoi(v.c_str()) != 0;
        else if (k == "LYRICS_ITALIC") c.lyrics_italic = atoi(v.c_str()) != 0;
        else if (k == "LYRICS_WEIGHT") c.lyrics_weight = std::clamp(atoi(v.c_str()), 100, 900);
        else if (k == "LYRICS_MAX_CHARS") c.lyrics_max_chars = std::clamp(atoi(v.c_str()), 0, 200);
        else if (k == "LYRICS_OFFSET_MS") c.lyrics_offset_ms = std::clamp(atoi(v.c_str()), -10000, 10000);
        else if (k == "LYRICS_FONT") c.lyrics_font = trim(v);
        else if (k == "COVER_ART") c.cover_art = atoi(v.c_str()) != 0;
    });
    // A preset replaces every binding, including ones the file leaves out or spells twice.
    if (preset) {
        for (const auto& [key, value] : preset->bindings) parse_binding(c, upper(key), value);
        c.controls_device = preset->name == "auto" ? 3 : preset->name == "keyboard" ? 1 : 2;
    }
    // radio.ini files from before 1.3.2 hold the old, smaller bar as numbers: move those (only if
    // unchanged) to the new size, centred at the same place.
    auto same = [](float a, float b) { return std::fabs(a - b) < 0.00005f; };
    if (same(c.bar_x, 0.4490f) && same(c.bar_w, 0.0940f)) { c.bar_x = 0.4350f; c.bar_w = 0.1220f; }
    if (same(c.bar_y, 0.2800f)) c.bar_y = 0.2850f;
    if (same(c.bar_h, 0.0042f)) c.bar_h = 0.0055f;
    if (same(c.bar_text, 0.0190f)) c.bar_text = 0.0250f;
    if (same(c.speaker_bar_x, 0.4490f)) c.speaker_bar_x = 0.4350f;
    return c;
}

Config load_config(const std::wstring& path)
{
    std::string text;
    return read_text(path,text) ? parse_config(text) : Config{};
}

std::wstring widen(const std::string& s)
{
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

std::string narrow(const std::wstring& w)
{
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

// Cut UTF-8 text to at most max_chars code points, adding an ellipsis when something was cut.
std::string utf8_cut(const std::string& s, int max_chars)
{
    if (max_chars <= 0) return s;
    int n = 0;
    size_t i = 0;
    while (i < s.size() && n < max_chars) {
        const unsigned char c = (unsigned char)s[i];
        i += c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 1;
        ++n;
    }
    if (i >= s.size()) return s;
    return s.substr(0, i) + "\xE2\x80\xA6";
}

const char kDefaultYoutube[] =
    "# GTA6 Custom Radio - YouTube / YouTube Music / SoundCloud links\n"
    "#\n"
    "# One link per line: a playlist, an album or a single video. YouTube Music links work too, and so do\n"
    "# SoundCloud links: a track, a set (playlist), or an artist's tracks or likes page.\n"
    "# Each link is a music source on the Custom station (switch with the source button shown in the\n"
    "# controls box while the radio wheel is open, or Page Down).\n"
    "# You can put a name before a link:\n"
    "#   Chill Mix=https://music.youtube.com/playlist?list=...\n"
    "# Lines starting with # are ignored. Changes count while the game runs: a link you put in is added\n"
    "# and a link you take out leaves Custom, a second or two after you save the file.\n"
    "\n";

// Use a stable identity for maps, but keep original links in the file, UI, and downloader.
static std::string youtube_key(const std::string &url) {
    auto canonical=fm::menu::youtube_identity(url);
    return canonical.empty() ? url : canonical;
}
std::vector<fm::Station> load_youtube(const std::wstring& path, bool* loaded = nullptr)
{
    std::vector<fm::Station> out;
    std::string text;
    const bool ok = read_text(path, text);
    if (loaded) *loaded = ok;
    if (!ok) return out;
    std::unordered_set<std::string> seen;
    for_each_line(text, [&](const std::string& raw) {
        const std::string line = trim(raw);
        if (line.empty() || line[0] == '#' || line[0] == ';') return;
        const size_t h = line.find("http");
        if (h == std::string::npos) return;
        std::string url = fm::menu::link_url(line.substr(h));
        if (url.empty() || !seen.insert(youtube_key(url)).second) return;
        std::string name = h > 0 ? trim(line.substr(0, h)) : std::string();
        if (!name.empty() && name.back() == '=') name = trim(name.substr(0, name.size() - 1));
        fm::Station s;
        s.name = widen(name);
        s.url = url;
        s.youtube = true;
        out.push_back(std::move(s));
    });
    return out;
}

const char kDefaultStreams[] =
    "# Live radio streams: one Name=https://... URL per line.\n"
    "# AAC and HLS (m3u8) are supported. Restart the game after editing.\n";

std::vector<fm::Station> load_streams(const std::wstring& path)
{
    std::vector<fm::Station> out;
    std::string text;
    if (!read_text(path, text)) {
        logf("custom-radio: could not read streams.txt");
        return out;
    }
    std::unordered_set<std::string> seen;
    unsigned line_number = 0;
    for_each_line(text, [&](const std::string& raw) {
        ++line_number;
        const std::string line = trim(raw);
        if (line.empty() || line[0] == '#' || line[0] == ';') return;
        const std::string url = fm::menu::stream_url(line);
        if (url.empty()) {
            logf("custom-radio: invalid stream URL on streams.txt line %u", line_number);
            return;
        }
        if (!seen.insert(url).second) return;
        const size_t h = line.find("http");
        std::string name = h ? trim(line.substr(0, h)) : std::string();
        if (!name.empty() && name.back() == '=') name = trim(name.substr(0, name.size() - 1));
        if (name.empty()) name = "Live Radio " + std::to_string(out.size() + 1);
        fm::Station s;
        s.name = widen(name);
        s.url = url;
        s.live_ffmpeg = true;
        out.push_back(std::move(s));
    });
    return out;
}

const char kDefaultPlex[] =
    "# GTA6 Custom Radio - Plex Media Server\n"
    "#\n"
    "# Plays the music on your Plex server on the Custom station. Fill in server= and token= below,\n"
    "# then restart the game.\n"
    "#\n"
    "# server: where Plex is, with its port, e.g. http://192.168.1.20:32400\n"
    "#   (http://127.0.0.1:32400 when Plex runs on this PC).\n"
    "# token: your Plex token. To find it: open Plex in a browser (app.plex.tv), open a song's ... menu >\n"
    "#   Get Info > View XML. The address of the page that opens ends with X-Plex-Token=<your token>.\n"
    "#   Keep it to yourself: it lets anyone use your Plex server.\n"
    "#\n"
    "# Then the music sources, one per line. Each is a source on Custom:\n"
    "#   *          every music playlist on the server (what you get when no line is given)\n"
    "#   library    all the music in your Plex music libraries, shuffled\n"
    "#   Road Trip  a music playlist, by its name\n"
    "#\n"
    "# Songs are downloaded from the server as they come up and kept in cache\\plex, up to cache_mb MB.\n"
    "# Lines starting with # are ignored.\n"
    "\n"
    "server=\n"
    "token=\n"
    "cache_mb=2048\n"
    "\n"
    "*\n";

struct PlexSetup {
    fm::PlexConfig cfg;
    std::vector<std::string> sources;   // playlist names, "library", "*"
    bool on() const { return !cfg.server.empty() && !cfg.token.empty(); }
};

PlexSetup load_plex(const std::wstring& path)
{
    PlexSetup p;
    std::string text;
    if (!read_text(path, text)) return p;
    for_each_line(text, [&](const std::string& raw) {
        const std::string line = trim(raw);
        if (line.empty() || line[0] == '#' || line[0] == ';') return;
        const size_t eq = line.find('=');
        std::string key = eq == std::string::npos ? std::string() : trim(line.substr(0, eq));
        for (char& c : key) c = (char)tolower((unsigned char)c);
        const std::string val = eq == std::string::npos ? std::string() : trim(line.substr(eq + 1));
        if (key == "server") p.cfg.server = val;
        else if (key == "token") p.cfg.token = val;
        else if (key == "cache_mb") p.cfg.cache_mb = atoi(val.c_str());
        else if (std::find(p.sources.begin(), p.sources.end(), line) == p.sources.end()) p.sources.push_back(line);
    });
    if (p.sources.empty()) p.sources.push_back("*");
    return p;
}

std::vector<fm::Station> load_stations(const std::wstring& path)
{
    std::vector<fm::Station> out;
    std::string text;
    if (!read_text(path, text)) return out;
    for_each_line(text, [&](const std::string& raw) {
        const std::string line = trim(raw);
        if (line.empty() || line[0] == '#' || line[0] == ';') return;
        // Name=URL  (split at the '=' that precedes "http")
        const size_t h = line.find("=http");
        if (h == std::string::npos) return;
        fm::Station s;
        s.name = widen(trim(line.substr(0, h)));
        s.url = trim(line.substr(h + 1));
        if (!s.name.empty()) out.push_back(std::move(s));
    });
    return out;
}

bool playable_music_name(std::wstring name) {
    for (auto& c : name) c = (wchar_t)towlower(c);
    for (const wchar_t* ext : {L".mp3",L".flac",L".wav",L".ogg",L".mp4",L".m4a",L".aac",L".wma"})
        if (name.size()>wcslen(ext) && name.ends_with(ext)) return true;
    return false;
}

// A Windows shortcut (.lnk) in the music folder: the folder (or song) it points to, or empty (issue #49:
// a big library kept elsewhere, linked instead of copied).
std::wstring shortcut_target(const std::wstring& lnk)
{
    std::wstring target;
    const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    IShellLinkW* link = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(ShellLink), nullptr, CLSCTX_INPROC_SERVER, __uuidof(IShellLinkW),
                                   reinterpret_cast<void**>(&link)))) {
        IPersistFile* file = nullptr;
        if (SUCCEEDED(link->QueryInterface(__uuidof(IPersistFile), reinterpret_cast<void**>(&file)))) {
            wchar_t path[MAX_PATH * 4] = {};
            if (SUCCEEDED(file->Load(lnk.c_str(), STGM_READ)) &&
                SUCCEEDED(link->GetPath(path, (int)std::size(path), nullptr, SLGP_RAWPATH)) && path[0]) {
                wchar_t expanded[MAX_PATH * 4] = {};
                const DWORD n = ExpandEnvironmentStringsW(path, expanded, (DWORD)std::size(expanded));
                target = (n && n <= std::size(expanded)) ? expanded : path;
            }
            file->Release();
        }
        link->Release();
    }
    if (SUCCEEDED(co)) CoUninitialize();
    return target;
}

bool ends_with_lnk(const std::wstring& name)
{
    return name.size() > 4 && _wcsicmp(name.c_str() + name.size() - 4, L".lnk") == 0;
}

void scan_music(const std::wstring& dir, std::vector<std::wstring>& out, int depth = 0)
{
    if (depth > 8 || out.size() > 100000) return;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        const std::wstring name = fd.cFileName;
        if (name == L"." || name == L"..") continue;
        const std::wstring full = dir + L"\\" + name;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            scan_music(full, out, depth + 1);
            continue;
        }
        if (ends_with_lnk(name)) {
            const std::wstring target = shortcut_target(full);
            const DWORD attr = target.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(target.c_str());
            if (attr == INVALID_FILE_ATTRIBUTES) {
                logf("custom-radio: the shortcut %s points nowhere that can be read", narrow(name).c_str());
            } else if (attr & FILE_ATTRIBUTE_DIRECTORY) {
                const size_t before = out.size();
                scan_music(target, out, depth + 1);
                logf("custom-radio: the shortcut %s: %zu songs in %s", narrow(name).c_str(), out.size() - before,
                     narrow(target).c_str());
            } else if (playable_music_name(target)) {
                out.push_back(target);
            }
            continue;
        }
        if (playable_music_name(name)) out.push_back(full);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

// Remembered between game sessions in state.ini
std::wstring g_state_path;
// Double-tap D-pad Right's "previous station": the last two of your stations (Custom or one of yours) you were on,
// newest first. Game stations don't count. Kept in state.ini, so it works right after starting the game.
uint32_t g_tap_last = 0, g_tap_prev = 0;
std::wstring g_data_dir;               // plugins\gta6-custom-radio

// A short message on screen (in the "Source: ..." spot), e.g. about a YouTube link being added.
std::string g_note;
unsigned long long g_note_ms = 0;
fm::menu::Menu g_menu;
std::string key_label(int);
void note(const std::string& text)
{
    if (g_menu.visible()) g_menu.message = text;
    g_note = text;
    g_note_ms = GetTickCount64();
    logf("custom-radio: %s", text.c_str());
}
bool g_last_custom = false;            // the player's last radio choice was Custom
std::string g_saved_source;            // legacy name + position for older profiles
std::string g_saved_id, pending_source;
std::string g_resume_source, g_resume_song;   // remember_position: the source id, and the song's file or id (UTF-8)
double g_resume_pos = 0;
std::array<std::string,fm::RadioEngine::kMaxStations> source_ids; // game tick owns these
std::string plex_scope, subsonic_scope;   // empty = off

// Persist opaque keys, not network addresses, credentials or link query parameters.
static std::string source_key(const char* prefix, const std::string& value) {
    uint64_t h=14695981039346656037ull;
    for(unsigned char ch:value) { h^=ch; h*=1099511628211ull; }
    return prefix+std::to_string(h);
}
static std::string youtube_id(const std::string& url) { return source_key("yt:", youtube_key(url)); }
static std::string server_list_id(const std::string& scope, const std::string& key) { return scope+source_key("list:",key); }
static std::string plex_id(const std::string& key) { return server_list_id(plex_scope,key); }
static std::string subsonic_id(const std::string& key) { return server_list_id(subsonic_scope,key); }
// A source of a music server that is on: its list may still have to be read.
static bool server_source(const std::string& id) {
    return (!plex_scope.empty() && id.starts_with(plex_scope)) ||
           (!subsonic_scope.empty() && id.starts_with(subsonic_scope));
}

int g_saved_station = -1;              // Custom's source (Local Music / stream index)
bool g_restore_pending = true;         // tune back to Custom after a load
double g_restore_wait = 0.0;

void save_state()
{
    if (g_state_path.empty()) return;
    if (FILE* f = _wfopen(g_state_path.c_str(), L"wb")) {
        if(!g_saved_id.empty()) fprintf(f,"custom_source_id=%s\n",g_saved_id.c_str());
        if(!g_resume_source.empty() && !g_resume_song.empty())
            fprintf(f,"resume_source=%s\nresume_song=%s\nresume_pos=%.1f\n",g_resume_source.c_str(),g_resume_song.c_str(),g_resume_pos);
        fprintf(f, "; GTA6 Custom Radio state (written by the plugin)\nlast_custom=%d\ncustom_station=%d\ncustom_source=%s\n",
                g_last_custom ? 1 : 0, g_saved_station, g_saved_source.c_str());
        if (g_tap_last) fprintf(f, "last_station=%08X\nprevious_station=%08X\n", g_tap_last, g_tap_prev);
        fclose(f);
    }
}

void load_state()
{
    std::string text;
    if (!read_text(g_state_path, text)) return;
    for_each_line(text, [](const std::string& raw) {
        const std::string line = trim(raw);
        const size_t eq = line.find('=');
        if (eq == std::string::npos || line[0] == ';') return;
        const std::string k = upper(trim(line.substr(0, eq)));
        const int v = atoi(line.c_str() + eq + 1);
        if (k == "LAST_CUSTOM") g_last_custom = v != 0;
        else if (k == "CUSTOM_SOURCE_ID") g_saved_id=trim(line.substr(eq+1));
        else if (k == "CUSTOM_SOURCE") g_saved_source = trim(line.substr(eq + 1));
        else if (k == "CUSTOM_STATION") g_saved_station = v;
        else if (k == "RESUME_SOURCE") g_resume_source = trim(line.substr(eq + 1));
        else if (k == "RESUME_SONG") g_resume_song = trim(line.substr(eq + 1));
        else if (k == "RESUME_POS") g_resume_pos = atof(line.c_str() + eq + 1);
        else if (k == "LAST_STATION") g_tap_last = (uint32_t)strtoul(line.c_str() + eq + 1, nullptr, 16);
        else if (k == "PREVIOUS_STATION") g_tap_prev = (uint32_t)strtoul(line.c_str() + eq + 1, nullptr, 16);
    });
}

// ---- input -------------------------------------------------------------------------------
using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
XInputGetStateFn g_xinput = nullptr;

bool game_focused()
{
    // Under Wine / Proton the game keeps running and reading the controller while another Linux window
    // has the focus, but Wine then reports no foreground window of ours. Treating that as "unfocused"
    // paused the radio and hid its HUD and controls while the game was still being played.
    static const bool wine = [] {
        HMODULE nt = GetModuleHandleW(L"ntdll.dll");
        return nt && GetProcAddress(nt, "wine_get_version") != nullptr;
    }();
    if (wine) return true;
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

struct EdgeKeys {
    bool prev[256] = {};
    bool pressed(int vk, bool focused)
    {
        if (vk <= 0 || vk > 255) return false;
        const bool down = focused && (GetAsyncKeyState(vk) & 0x8000) != 0;
        const bool e = down && !prev[vk];
        prev[vk] = down;
        return e;
    }
};

WORD g_pad_prev = 0;
WORD g_pad_now = 0;
BYTE g_lt = 0, g_rt = 0;
bool g_custom_live = false;            // in a vehicle, radio on, Custom tuned (last tick)
fm::StationControls g_ctl;             // which station the buttons control: Custom, or one of yours
bool g_game_sound = false;             // Custom goes through the game's own sound engine
// The Vault, a hidden station with a single 83-minute show: its track list is the one Custom's copied station starts
// from (the native station replaces it with Custom's own at once) and the one the native station's fallback goes
// back to. No station on the wheel plays it.
constexpr uint32_t kVaultStation = 0x914C61B6u;
double g_music_only_timer = 0.0;       // seconds until Custom is set to songs only again
int g_game_sound_tries = 0;            // game-sound hookup retries left
double g_game_sound_retry = 1.0;
std::wstring g_dir;                    // the plugin's data folder
bool g_custom_here = false;            // Custom tuned near you, playing or paused (last tick)
bool g_custom_speaker_near = false;    // a radio object within hearing range is on and tuned to Custom
constexpr float kSpeakerHearing = 40.0f;   // metres: about where the game's own speaker sound fades out
int g_song_state = 0;                  // progress bar: 0 = not set up, 1 = running, 2 = unavailable
bool g_bar_show_last = false;

unsigned long long g_source_ms = 0;    // when the music source was switched (shown on screen briefly)
// "Now playing" card: the song after a skip, a station or source switch (or every song with now_playing=2).
fm::NowPlayingCard g_np;

// Accents as single characters (NFC): many YouTube titles write "ä" as "a" plus a combining mark, which the game's
// wheel font joins but the overlay's fonts can't draw, so the card showed broken umlauts (issue #81).
std::string nfc(const std::string& t)
{
    if (std::all_of(t.begin(), t.end(), [](unsigned char c) { return c < 0x80; })) return t;
    const std::wstring w = widen(t);
    const int n = NormalizeString(NormalizationC, w.c_str(), (int)w.size(), nullptr, 0);
    if (n <= 0) return t;
    std::wstring out((size_t)n, L'\0');
    const int m = NormalizeString(NormalizationC, w.c_str(), (int)w.size(), out.data(), n);
    if (m <= 0) return t;
    out.resize((size_t)m);
    return narrow(out);
}

// At most 48 characters (UTF-8), "..." when cut.
std::string np_cut(std::string t)
{
    t = nfc(t);
    size_t chars = 0, i = 0;
    for (; i < t.size(); ++i) {
        if (((unsigned char)t[i] & 0xC0) == 0x80) continue;
        if (chars == 48) break;
        ++chars;
    }
    if (i < t.size()) { t.resize(i); while (!t.empty() && t.back() == ' ') t.pop_back(); t += "..."; }
    return t;
}
vise::NativeHandle g_custom_veh{};     // the car Custom was playing in (kept after getting out)
vise::NativeHandle previous_car_for_tap{};   // the car the double-tap Right timer counts seconds in
bool g_outside_last = false;
int g_outside_kind = 0;                 // 0 = none, 1 = the car (from outside), 2 = a radio object
double g_radio_scan = 0.0;              // seconds until the radio objects are checked again
bool g_radio_found = false;             // a radio object near you plays Custom
vise::Vec3 g_radio_pos{};
float g_radio_dist = 0.0f;
double g_spatial_log = 0.0;
double g_outside_grace = 0.0;
int g_game_vol = -1;                   // game stations' volume 0..100 (-1 = not loaded yet)
int g_game_vol_applied = -1;           // last value set on g_game_vol_veh
vise::NativeHandle g_game_vol_veh{};
double g_game_vol_timer = 0.0;
unsigned long long g_vol_ms = 0;       // last volume change (for the volume bar)
int g_vol_shown = 0;                   // value the volume bar shows
int g_vol_dir = 0;                     // D-pad held: +1 / -1
double g_vol_repeat = 0.0;
int g_radio_on_last = -1;

bool g_pad_sony = false, g_pad_xinput = false;   // controllers seen in the last poll
bool g_pad_stick = false;                        // an XInput stick is pushed well past its dead zone
struct PadPromptFamily {
    WORD prev_sony=0, prev_xbox=0, pending_mirror=0;
    bool xbox=false;
    void update(WORD sony,WORD xb,bool has_sony,bool has_xbox) {
        const WORD sony_edge=sony & ~prev_sony, xbox_edge=xb & ~prev_xbox;
        // A mapper can lag the native report by one poll. Match only an unpaired edge,
        // never the whole held state: a different button or a later press still takes over.
        if (has_sony!=has_xbox) xbox=has_xbox;
        else if (xbox_edge & ~(sony_edge|pending_mirror)) xbox=true;
        else if (sony_edge) xbox=false;
        pending_mirror=has_sony && has_xbox ? (sony_edge & ~xbox_edge) : 0;
        prev_sony=sony;
        prev_xbox=xb;
    }
} g_pad_prompts;

// ---- controllers through the runner's SDL3 (Larp 1.3+) -------------------------------------
// Larp 1.3 reads controllers with SDL3, and inside the game XInput then reports none. The runner's
// SDL3.dll is already loaded and has the pads open: their state is read with SDL's own getters (no hook,
// nothing opened or changed), the way other mods do on Larp.
struct SdlPads {
    using GetGamepadsFn = uint32_t* (__cdecl*)(int*);
    using FromIdFn = void* (__cdecl*)(uint32_t);
    using ButtonFn = bool (__cdecl*)(void*, int);
    using AxisFn = int16_t (__cdecl*)(void*, int);
    using TypeFn = int (__cdecl*)(void*);
    using FreeFn = void (__cdecl*)(void*);
    GetGamepadsFn get_gamepads = nullptr;
    FromIdFn from_id = nullptr;
    ButtonFn button = nullptr;
    AxisFn axis = nullptr;
    TypeFn type = nullptr, real_type = nullptr;
    static bool sony_family(int real,int mapped) {
        // Xbox 360/One and PS3/4/5 are known physical types. Fall back on mappings
        // only when SDL does not recognize the real family (e.g. generic pads).
        const int effective=real>=2 && real<=6 ? real : mapped;
        return effective>=4 && effective<=6;
    }
    FreeFn sdl_free = nullptr;
    bool tried = false, ok = false, told = false, ids_ready = false;
    std::vector<uint32_t> ids;
    unsigned long long ids_at = 0;

    void init()
    {
        tried = true;
        HMODULE m = GetModuleHandleW(L"SDL3.dll");
        if (!m) return;
        get_gamepads = reinterpret_cast<GetGamepadsFn>(GetProcAddress(m, "SDL_GetGamepads"));
        from_id = reinterpret_cast<FromIdFn>(GetProcAddress(m, "SDL_GetGamepadFromID"));
        button = reinterpret_cast<ButtonFn>(GetProcAddress(m, "SDL_GetGamepadButton"));
        axis = reinterpret_cast<AxisFn>(GetProcAddress(m, "SDL_GetGamepadAxis"));
        type = reinterpret_cast<TypeFn>(GetProcAddress(m, "SDL_GetGamepadType"));
        real_type = reinterpret_cast<TypeFn>(GetProcAddress(m, "SDL_GetRealGamepadType"));
        sdl_free = reinterpret_cast<FreeFn>(GetProcAddress(m, "SDL_free"));
        ok = get_gamepads && from_id && button && axis && sdl_free;
    }

    // Buttons (XInput bits), triggers 0-255; *sony = a PlayStation pad. False when there's no SDL pad.
    bool read(uint16_t& sony_buttons,uint16_t& xbox_buttons,uint8_t* lt,uint8_t* rt,bool& sony,bool& xbox)
    {
        if (!tried || (!ok && GetTickCount64() - ids_at > 5000)) {   // SDL3 may load after the plugin
            ids_at = GetTickCount64();
            init();
        }
        if (!ok) return false;
        const unsigned long long now = GetTickCount64();
        if (!ids_ready || now - ids_at >= 500) {
            ids_ready = true;
            ids_at = now;
            ids.clear();
            int n = 0;
            if (uint32_t* list = get_gamepads(&n)) {
                ids.assign(list, list + std::max(0, n));
                sdl_free(list);
            }
        }
        bool any = false;
        // SDL_GamepadButton: south, east, west, north, back, guide, start, left stick, right stick,
        // left shoulder, right shoulder, d-pad up, down, left, right. Positions, so Cross = A on both pads.
        static const uint16_t kMap[15] = {XINPUT_GAMEPAD_A, XINPUT_GAMEPAD_B, XINPUT_GAMEPAD_X, XINPUT_GAMEPAD_Y,
                                          XINPUT_GAMEPAD_BACK, 0, XINPUT_GAMEPAD_START, XINPUT_GAMEPAD_LEFT_THUMB,
                                          XINPUT_GAMEPAD_RIGHT_THUMB, XINPUT_GAMEPAD_LEFT_SHOULDER,
                                          XINPUT_GAMEPAD_RIGHT_SHOULDER, XINPUT_GAMEPAD_DPAD_UP,
                                          XINPUT_GAMEPAD_DPAD_DOWN, XINPUT_GAMEPAD_DPAD_LEFT, XINPUT_GAMEPAD_DPAD_RIGHT};
        for (uint32_t id : ids) {
            void* pad = from_id(id);   // only pads the runner has open; never opens one itself
            if (!pad) continue;
            any = true;
            // SDL_GamepadType: 4 = PS3, 5 = PS4, 6 = PS5.
            const int real=real_type ? real_type(pad) : 0;
            const bool ps=sony_family(real,type ? type(pad) : 0);
            if (ps) sony=true; else xbox=true;
            auto &buttons=ps ? sony_buttons : xbox_buttons;
            for (int i=0;i<15;++i)
                if (kMap[i] && button(pad,i)) buttons|=kMap[i];
            *lt = std::max<uint8_t>(*lt, (uint8_t)(std::max<int>(0, axis(pad, 4)) * 255 / 32767));
            *rt = std::max<uint8_t>(*rt, (uint8_t)(std::max<int>(0, axis(pad, 5)) * 255 / 32767));
        }
        if (any && !told) {
            told = true;
            logf("controller: reading %zu controller(s) through the runner's SDL3", ids.size());
        }
        return any;
    }
};
SdlPads g_sdl_pads;

void poll_pad()
{
    g_pad_prev = g_pad_now;
    g_pad_now = 0;
    g_lt = g_rt = 0;
    uint16_t b=0, xb=0;
    uint8_t lt = 0, rt = 0;
    g_pad_sony = fm::ds_pad_state(&b, &lt, &rt);
    g_pad_xinput = false;
    g_pad_stick = false;
    // Every connected XInput controller counts: a virtual one (vise-mnk, bundled with VISE) in the first
    // slot would otherwise hide the real one.
    for (DWORD i = 0; g_xinput && i < 4; ++i) {
        XINPUT_STATE st{};
        if (g_xinput(i, &st) == ERROR_SUCCESS) {
            g_pad_xinput = true;
            xb |= st.Gamepad.wButtons;
            for (SHORT v : {st.Gamepad.sThumbLX, st.Gamepad.sThumbLY, st.Gamepad.sThumbRX, st.Gamepad.sThumbRY})
                if (std::abs(int(v)) > 16000) g_pad_stick = true;
            g_lt = std::max(g_lt, st.Gamepad.bLeftTrigger);
            g_rt = std::max(g_rt, st.Gamepad.bRightTrigger);
        }
    }
    // The PlayStation controller read directly counts too, even when an Xbox-style controller is there.
    // Under DSX / DS4Windows the same press arrives from both and simply sets the same button.
    if (g_pad_sony) {
        g_lt = std::max(g_lt, lt);
        g_rt = std::max(g_rt, rt);
    }
    // Controllers the runner reads with SDL3 (Larp 1.3+), where XInput sees none.
    uint8_t slt=0,srt=0;
    if (g_sdl_pads.read(b,xb,&slt,&srt,g_pad_sony,g_pad_xinput)) {
        g_lt=std::max(g_lt,slt);
        g_rt=std::max(g_rt,srt);
    }
    g_pad_now=b|xb;
    g_pad_prompts.update(b,xb,g_pad_sony,g_pad_xinput);
}

// The device the player used last, for controls_preset=auto: keyboard / mouse or a controller.
// Windows' last-input time moves only for keyboard and mouse input; controllers (XInput, the
// DualSense read directly, SDL) never touch it, so it tells the two apart without hooks.
struct LastInput {
    bool keyboard = true, stick = false, trigger = false;
    DWORD kbm_time = 0;
    uint64_t kbm_ms = 0;
    void update(bool focused, WORD pressed, bool stick_out, bool trigger_down, uint64_t now) {
        LASTINPUTINFO li{sizeof li};
        if (GetLastInputInfo(&li) && li.dwTime != kbm_time) {
            const bool first = kbm_time == 0;
            kbm_time = li.dwTime;
            if (!first && focused) { keyboard = true; kbm_ms = now; }
        }
        // A new press, a stick leaving the centre or a trigger going down: not a stick resting
        // off-centre or a trigger held from before.
        const bool pad = pressed || (stick_out && !stick) || (trigger_down && !trigger);
        stick = stick_out;
        trigger = trigger_down;
        // A keyboard / mouse mapper (such as vise-mnk) echoes the same input as a virtual controller;
        // a controller move right after keyboard or mouse input is that echo, not a switch.
        if (pad && now - kbm_ms > 250) keyboard = false;
    }
} g_last_input;

bool pad_combo(WORD combo)
{
    if (!combo) return false;
    return (g_pad_now & combo) == combo && (g_pad_prev & combo) != combo;
}

// ---- state ---------------------------------------------------------------------------------
Config g_cfg;
// The wheel opener belongs to the game. A binding of UP fires on a fresh
// press with or without LEFT held. Do not use the HUD's longer fade timeout
// for input. Poll even when the legend, song bar and wheel volume are off.
static bool playback_input_allowed(bool focused,bool paused,bool menu) {
    return focused && !paused && !menu;
}
// On return, sample the edges once without acting on keys pressed in other
// apps or a menu. Repeating pad actions also need a release, not just an edge.
struct PlaybackGate {
    bool enabled=false;
    WORD blocked=0;
    bool sample(bool allow,WORD pad) {
        const bool ready=enabled && allow;
        enabled=allow;
        blocked=ready ? WORD(blocked & pad) : pad;
        return ready;
    }
};
static bool wheel_input_open(bool custom_wheel,uint64_t seen,uint64_t now) {
    return custom_wheel && seen && now>=seen && now-seen<120;
}

#include "wheel_keys.inc"
#include "hud_corners.inc"

// Radio metadata can arrive before the HUD opens and can stop updating
// while a speaker is still open. Use the HUD for the transition boundaries,
// not to grant radio input. Retain the query-only path on unknown layouts.
struct WheelSession {
    // The game asks for the wheel's song lines about every 125 ms, so a 120 ms
    // timeout closed the car HUD on every gap and reopened it on the next query.
    // Keep the car timeout above that cadence, as the speaker one already is.
    static constexpr uint64_t input_ms=80, car_timeout_ms=400, speaker_timeout_ms=400;
    uint64_t first=0,last=0;
    bool speaker=false,visible=false,speaker_hud=false;
    fm::WheelFade fade;

    bool close(uint64_t when,uint64_t now){
        fade.end(when);
        if(!visible || fade.sample(now)<=0)*this={};
        return false;
    }
    bool update(bool allowed,bool car,bool held,uint64_t seen,uint64_t now,
                fm::WheelHud hud=fm::WheelHud::unknown){
        if(!allowed || !seen || seen>now){
            *this={};
            return false;
        }
        // In a car the song queries usually come every frame, but at a low frame rate they can
        // be 120-160 ms apart: the wheel then flickered closed and open. While the game itself
        // shows the wheel, allow the speaker's gap and stay open between queries.
        const bool shown=car && hud==fm::WheelHud::shown;
        const uint64_t timeout=car && !shown ? car_timeout_ms : speaker_timeout_ms;
        const uint64_t age=now-seen;
        if(first && (speaker==car || seen<last))*this={};
        // Pressing the opener can precede the game's hold threshold. Do not
        // start the car clock until the screen is actually shown. Keep the
        // physical release edge even if the HUD outlives the button press.
        if(car && (!held || hud==fm::WheelHud::hidden))return close(now,now);

        // Some speaker screens supply song lines before quick-select appears.
        // Preserve that entry. A confirmed shown -> hidden edge, however,
        // outranks lingering song requests and the dropout timer.
        if(car)speaker_hud=false;
        if(speaker_hud && (hud==fm::WheelHud::hidden ||
            (hud==fm::WheelHud::unknown && (fade.exiting || !first)))){
            close(now,now);
            // Do not reopen on the tail of the same metadata burst, even
            // if a late request arrives on the last frame of the fade.
            speaker_hud=first || age<input_ms;
            return false;
        }
        if(age>=timeout)return close(seen+timeout,now);
        if(first && seen-last>=timeout && !fade.exiting)*this={};
        const bool fresh=age<input_ms;
        if(!first || fade.exiting){
            if(!fresh){
                if(fade.exiting)close(now,now);
                return false;
            }
            // Anchor to first evidence, not to the frame that confirms it.
            // Never backdate a car opening to a background metadata lookup.
            fade.begin(car || fade.exiting ? now : seen);
            first=seen;
            speaker=!car;
        }
        if(speaker && hud==fm::WheelHud::shown)speaker_hud=true;
        last=seen;
        // A speaker signal already identifies the Custom song-line request.
        // Waiting for its next update could miss the entire native ramp.
        if(speaker || seen!=first)visible=true;
        return fresh || (shown && visible);
    }
};

// Play / pause and repeat on one button (the controller presets put play / pause on R3, repeat's
// default): a tap plays / pauses and a hold repeats.
static bool pause_shares_repeat() {
    return g_cfg.pad_wheel_pause && g_cfg.pad_wheel_pause==g_cfg.pad_wheel_hold_repeat;
}
// The anytime play / pause button (pad_pause). On the hold-to-repeat button it plays / pauses on a
// tap, when you let go, so a hold for repeat doesn't pause. It also does the wheel's play / pause
// when both are the same button: one press, one change (two made it pause and play again at once).
static bool pad_pause_pressed(uint64_t now) {
    const WORD c=g_cfg.pad_pause;
    if(!c)return false;
    if(c!=g_cfg.pad_wheel_hold_repeat)return pad_combo(c);
    static fm::WheelHold tap;
    const uint64_t ms=uint64_t(std::lround(std::clamp(g_cfg.repeat_hold_seconds,0.f,10.f)*1000));
    return tap.poll(c,true,true,ms,true,g_pad_now,now)==fm::WheelHold::tap;
}
// A wheel song button that is also a hold button skips on release instead (WheelHolds).
static bool hold_shared(WORD chord) {
    return chord && (chord==g_cfg.pad_wheel_pause || chord==g_cfg.pad_wheel_hold_next_source ||
                     chord==g_cfg.pad_wheel_hold_prev_source || chord==g_cfg.pad_wheel_hold_repeat);
}
static int track_step(bool next,bool previous,bool custom_wheel,uint64_t seen,uint64_t now) {
    if(wheel_input_open(custom_wheel,seen,now)) {
        constexpr WORD shoulders=XINPUT_GAMEPAD_LEFT_SHOULDER|XINPUT_GAMEPAD_RIGHT_SHOULDER;
        auto pressed=[&](WORD chord) {
            return !hold_shared(chord) && pad_combo(chord) && (g_pad_now & shoulders & ~chord)==0;
        };
        next=next || pressed(g_cfg.pad_wheel_next_track);
        previous=previous || pressed(g_cfg.pad_wheel_prev_track);
    }
    // An overlapping anytime shortcut must never advance two songs.
    return int(next)-int(previous);
}
// Hold actions on the open wheel, and the song taps that share their buttons.
struct WheelHolds {
    fm::WheelHold next_song,prev_song,next_source,prev_source,pause,repeat;
    struct Fired {bool next_song=false,prev_song=false,next_source=false,prev_source=false,pause=false,repeat=false;};
    Fired poll(bool open,WORD pad,uint64_t now) {
        auto ms=[](float s){return uint64_t(std::lround(std::clamp(s,0.f,10.f)*1000));};
        const uint64_t source_ms=ms(g_cfg.source_hold_seconds),pause_ms=ms(g_cfg.pause_hold_seconds),
                       repeat_ms=ms(g_cfg.repeat_hold_seconds);
        auto partner_ms=[&](WORD c){
            return c==g_cfg.pad_wheel_hold_repeat?repeat_ms:c==g_cfg.pad_wheel_pause?pause_ms:source_ms;
        };
        using G=fm::WheelHold;
        auto tap=[&](G& s,WORD c){
            return hold_shared(c) && s.poll(c,true,true,partner_ms(c),open,pad,now)==G::tap;
        };
        auto held=[&](G& s,WORD c,uint64_t hold_ms){return s.poll(c,false,true,hold_ms,open,pad,now)==G::hold;};
        Fired f;
        f.next_song=tap(next_song,g_cfg.pad_wheel_next_track);
        f.prev_song=tap(prev_song,g_cfg.pad_wheel_prev_track);
        f.next_source=held(next_source,g_cfg.pad_wheel_hold_next_source,source_ms);
        f.prev_source=held(prev_source,g_cfg.pad_wheel_hold_prev_source,source_ms);
        if(pause_shares_repeat()) {
            // One button: a press shorter than the repeat hold plays / pauses, the hold repeats.
            const auto g=repeat.poll(g_cfg.pad_wheel_hold_repeat,true,true,repeat_ms,open,pad,now);
            f.pause=g==G::tap && g_cfg.pad_pause!=g_cfg.pad_wheel_pause;   // else pad_pause does it
            f.repeat=g==G::hold;
        } else {
            f.pause=held(pause,g_cfg.pad_wheel_pause,pause_ms) && g_cfg.pad_pause!=g_cfg.pad_wheel_pause;
            f.repeat=held(repeat,g_cfg.pad_wheel_hold_repeat,repeat_ms);
        }
        return f;
    }
};
WheelHolds wheel_holds;
// Both triggers are also driving controls. Ignore each input that was
// already down before the wheel opened until that input is released.
struct WheelSeek {
    unsigned blocked=0;
    int direction=0;
    uint64_t repeat_at=0, last_seen=0;

    int poll(bool eligible,uint64_t seen,uint64_t now,BYTE lt,BYTE rt,
             bool key_forward,bool key_back,int seconds) {
        constexpr unsigned right=1,left=2,forward=4,back=8;
        const unsigned down=(rt>30?right:0) | (lt>30?left:0) |
                            (key_forward?forward:0) | (key_back?back:0);
        const bool fresh=seen!=last_seen;
        last_seen=seen;
        if(!wheel_input_open(eligible,seen,now)){
            blocked=down;
            direction=0;
            return 0;
        }
        blocked&=down;
        const auto pressed=down & ~blocked;
        const int dir=int(bool(pressed & (right|forward)))-int(bool(pressed & (left|back)));
        if(!dir){direction=0;return 0;}
        // Never start or repeat on the HUD's last cached frame after closing.
        if(!fresh || (dir==direction && now<repeat_at))return 0;
        direction=dir;
        repeat_at=now+250;
        const bool full=((pressed & right) && rt>200) || ((pressed & left) && lt>200);
        return dir*(full?std::clamp(seconds,1,fm::menu::max_seek_step_seconds):1);
    }
};
// A speaker issues fewer song queries than a vehicle. Allow a current HUD
// sample to bridge a query gap only for an already confirmed Custom speaker.
// Neither a nearby radio nor quick-select alone is permission to seek.
static uint64_t seek_sample(const WheelSession& session,bool car,bool menu_open,bool custom,
                            fm::WheelHud hud,uint64_t seen,uint64_t now){
    // The car wheel the game shows is open now, between its song queries too.
    if(car)return menu_open && custom ? (hud==fm::WheelHud::shown ? now : seen) : 0;
    if(!seen || now<seen || session.fade.exiting)return 0;
    if(session.visible && session.speaker && session.speaker_hud &&
       hud==fm::WheelHud::shown && now-seen<WheelSession::speaker_timeout_ms)return now;
    return menu_open ? seen : 0;
}
WheelSeek wheel_seek;
fm::RadioEngine g_engine;
// The stations of your own, one per folder in stations\ (station i + 1 on the wheel,
// right after Custom). Each with songs has its own engine, playing into its own buffer whenever the game plays that
// station near you; one with none plays Custom's music (and counts as Custom here).
struct ExtraStation {
    std::wstring dir;
    std::string name;
    int id = 0;              // permanent (station.ini), so a save keeps the station: its hash is joaat("VIP_RADIO_CUSTOM<id>")
    uint32_t hash = 0;
    std::wstring logo;       // logo.png / .jpg in its folder, or empty (Custom's picture)
    std::vector<std::wstring> files;
    // Chunk C: station.ini source = local (default) / spotify / apple / tidal / youtube (+ link = ...) / a link.
    std::string source, link;
    fm::Station src;         // what its engine plays
    bool streaming = false;  // an app or a link instead of its folder's songs
    bool is_auto = false;    // made for a source turned on for Custom (station.ini auto = 1)
    int custom_index = -1;   // that source's place on Custom (taken off it while this station is there)
    // D2: its own settings (station.ini shuffle = / volume =); -1 = Custom's.
    int shuffle = -1;
    int volume = -1;
    // Its place in the world (station.ini world_genre = / world_share =): "" / -1 = the general setting (world_share is
    // then shared with Custom and the other stations without one).
    std::string world_genre;
    int world_share = -1;
    // On the wheel or not (station.ini on_wheel = 0 hides it, keeping everything) and its place among your stations
    // (position = 1, 2, ...; 0 = after those, by number).
    bool on_wheel = true;
    int position = 0;
    // Groups: a folder in stations\ with a group.ini in it is one station on the wheel (its name, logo.png, number and
    // settings are the group folder's, in group.ini), and each of its subfolders is a station in it; the source button
    // switches between them. group: for a station in a group, its group folder (lower case) while the stations are
    // found; members: a group's stations (empty = not a group).
    std::string group;
    bool is_group = false;
    struct Member {
        std::string name;
        std::wstring dir;
        fm::Station src;
        std::vector<std::wstring> files;
        bool streaming = false;
        int custom_index = -1;
        std::wstring logo;   // its own logo (shown on the plugin's card while it plays, when the song has no picture)
        int shuffle = -1;    // its own settings (its station.ini); -1 = the group's, else Custom's
        int volume = -1;
        int source = -1;     // its place among the group's sources (-1 = nothing to play: left out)
    };
    std::vector<Member> members;
    std::string rename_to;   // the folder gets this name at the next game start (station.ini rename_folder = 1)
};
// A source turned on for Custom that becomes a station of its own with separate_stations=1.
struct AutoSource {
    fm::Station st;
    int custom_index = -1;
};
std::vector<ExtraStation> g_extras;
// Safety: the stations a save may still name that aren't on the wheel now (hidden, switch off, folder removed): the
// game is told they're Custom, so a car tuned to one plays Custom instead of finding no station.
std::vector<uint32_t> g_absent_hashes;
std::vector<std::pair<std::string, std::wstring>> g_left_out;   // stations that don't fit on the wheel: name, folder
std::vector<std::pair<std::string, std::wstring>> g_hidden;     // stations hidden by station.ini on_wheel = 0: name, folder
std::map<std::wstring, std::pair<bool, int>> g_start_wheel;      // each station folder's on_wheel and position when the game started
std::vector<std::string> g_rename_notes;   // folder renames that failed at startup: shown once you're in a car

// A station name that also works as a folder name, or why not ("" = fine). Checked when you save it in the menu and
// again before a folder is renamed.
std::string station_name_problem(const std::string& name)
{
    if (name.empty()) return "Enter a station name.";
    size_t chars = 0;
    for (unsigned char c : name) chars += (c & 0xC0) != 0x80;
    if (chars > 40) return "Keep the name to 40 characters or fewer.";
    std::string bad;
    for (unsigned char c : name) {
        if (c < 0x20) return "Station names can't contain control characters.";
        if (strchr("<>:\"/\\|?*", c) && bad.find((char)c) == std::string::npos) { if (!bad.empty()) bad += ' '; bad += (char)c; }
    }
    if (!bad.empty()) return "Station names can't contain " + bad + ". Remove them and save again.";
    if (name.back() == '.' || name.back() == ' ') return "A station name can't end with a dot or a space.";
    std::string up;
    for (char c : name.substr(0, name.find('.'))) up += (char)toupper((unsigned char)c);
    while (!up.empty() && up.back() == ' ') up.pop_back();
    static const char* const kReserved[] = {"CON", "PRN", "AUX", "NUL", "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7",
                                            "COM8", "COM9", "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"};
    for (const char* r : kReserved)
        if (up == r) return "Windows keeps the name " + std::string(r) + " for itself. Choose another name.";
    return "";
}
bool same_name(const std::string& a, const std::string& b) { return _wcsicmp(widen(a).c_str(), widen(b).c_str()) == 0; }
std::wstring folder_name(const std::wstring& dir)
{
    const size_t cut = dir.find_last_of(L"\\/");
    return cut == std::wstring::npos ? dir : dir.substr(cut + 1);
}

// At startup, before the folders are read: a station renamed in the menu gets its folder renamed to match. A rename
// that can't be done leaves the folder as it is (the station keeps its new name) and is tried again next time.
void rename_station_folders(const std::wstring& root)
{
    std::vector<std::wstring> dirs;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((root + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        const std::wstring n = fd.cFileName;
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && n != L"." && n != L"..") dirs.push_back(n);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    for (const std::wstring& n : dirs) {
        const std::wstring from = root + L"\\" + n, ini = from + L"\\station.ini";
        if (!GetPrivateProfileIntW(L"station", L"rename_folder", 0, ini.c_str())) continue;
        wchar_t buf[256] = {};
        GetPrivateProfileStringW(L"station", L"name", L"", buf, 256, ini.c_str());
        const std::string name = narrow(buf);
        const std::string problem = station_name_problem(name);
        if (!problem.empty() || buf == n) {
            if (!problem.empty()) logf("stations: folder %s not renamed to \"%s\": %s", narrow(n).c_str(), name.c_str(), problem.c_str());
            WritePrivateProfileStringW(L"station", L"rename_folder", nullptr, ini.c_str());
            continue;
        }
        const std::wstring to = root + L"\\" + buf;
        const bool case_only = _wcsicmp(buf, n.c_str()) == 0;
        if (!case_only && GetFileAttributesW(to.c_str()) != INVALID_FILE_ATTRIBUTES) {
            g_rename_notes.push_back("Couldn't rename the folder " + narrow(n) + " to " + name +
                                     ": another folder already has that name. Rename or move one of them.");
            logf("stations: %s", g_rename_notes.back().c_str());
            continue;
        }
        if (MoveFileExW(from.c_str(), to.c_str(), 0)) {
            WritePrivateProfileStringW(L"station", L"rename_folder", nullptr, (to + L"\\station.ini").c_str());
            logf("stations: folder %s renamed to %s (as the station's name)", narrow(n).c_str(), name.c_str());
        } else {
            const DWORD e = GetLastError();
            g_rename_notes.push_back("Couldn't rename the folder " + narrow(n) + " to " + name +
                                     (e == ERROR_SHARING_VIOLATION || e == ERROR_ACCESS_DENIED
                                          ? " (it's open somewhere). It will try again next time."
                                          : ". It will try again next time."));
            logf("stations: %s (error %lu)", g_rename_notes.back().c_str(), e);
        }
    }
}
// Groups from the menu: a station's page saves where its folder should go (station.ini move_to_group = a group folder, or
// - for none), and at the next start, before the stations are found, the folder moves into or out of that group folder.
// While the game runs a station's songs are open, so a folder can't move safely then. A folder that can't move stays where
// it is and says why once you're in a car.
void move_group_folders(const std::wstring& root)
{
    auto dirs = [](const std::wstring& at) {
        std::vector<std::wstring> out;
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((at + L"\\*").c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return out;
        do {
            const std::wstring n = fd.cFileName;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && n != L"." && n != L"..") out.push_back(n);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
        return out;
    };
    auto is_group = [&](const std::wstring& n) { return GetFileAttributesW((root + L"\\" + n + L"\\group.ini").c_str()) != INVALID_FILE_ATTRIBUTES; };
    struct Folder { std::wstring dir, leaf, group; };   // group: the group folder it is in now ("" = none)
    std::vector<Folder> all;
    for (const std::wstring& n : dirs(root)) {
        if (!is_group(n)) { all.push_back({root + L"\\" + n, n, L""}); continue; }
        for (const std::wstring& m : dirs(root + L"\\" + n)) all.push_back({root + L"\\" + n + L"\\" + m, m, n});
    }
    for (const Folder& f : all) {
        wchar_t buf[256] = {};
        GetPrivateProfileStringW(L"station", L"move_to_group", L"", buf, 256, (f.dir + L"\\station.ini").c_str());
        std::wstring to = buf;
        if (to.empty()) continue;
        if (to == L"-") to.clear();
        auto done = [](const std::wstring& dir) { WritePrivateProfileStringW(L"station", L"move_to_group", nullptr, (dir + L"\\station.ini").c_str()); };
        const std::string what = narrow(f.leaf), where = to.empty() ? " out of the group " + narrow(f.group) : " into the group " + narrow(to);
        if (_wcsicmp(to.c_str(), f.group.c_str()) == 0) { done(f.dir); continue; }
        if (!to.empty() && !is_group(to)) {
            g_rename_notes.push_back("Couldn't move " + what + where + ": that group's folder is gone.");
            logf("stations: %s", g_rename_notes.back().c_str());
            done(f.dir);
            continue;
        }
        const std::wstring dest = (to.empty() ? root : root + L"\\" + to) + L"\\" + f.leaf;
        if (GetFileAttributesW(dest.c_str()) != INVALID_FILE_ATTRIBUTES) {
            g_rename_notes.push_back("Couldn't move " + what + where + ": a folder there already has that name. Rename one of them.");
            logf("stations: %s", g_rename_notes.back().c_str());
            continue;
        }
        if (MoveFileExW(f.dir.c_str(), dest.c_str(), 0)) {
            done(dest);
            logf("stations: folder %s moved%s (asked for on its page)", what.c_str(), where.c_str());
        } else {
            const DWORD e = GetLastError();
            g_rename_notes.push_back("Couldn't move " + what + where +
                                     (e == ERROR_SHARING_VIOLATION || e == ERROR_ACCESS_DENIED ? " (it's open somewhere)." : ".") +
                                     " It will try again next time.");
            logf("stations: %s (error %lu)", g_rename_notes.back().c_str(), e);
        }
    }
}
bool g_started_separate = false;   // Separate stations was on when the game started (it takes effect then)
std::unique_ptr<fm::RadioEngine> g_xeng[fm::kMaxExtraStations];
std::thread g_xwatch[fm::kMaxExtraStations];   // a local station's folder watch (new songs while the game runs)
// Chunk B: the station of your own tuned in the car you sit in (its index, -1 = none / Custom / a game station): the
// controls, the song bar and the "now playing" card follow its engine.
int& g_cur_x = g_ctl.cur;
bool& g_x_live = g_ctl.live;   // in a vehicle, radio on, one of your stations (with its own music) tuned
bool x_here() { return g_ctl.here(); }
fm::RadioEngine& cur_engine() { return (g_cur_x >= 0 && g_xeng[g_cur_x]) ? *g_xeng[g_cur_x] : g_engine; }
bool our_live() { return g_custom_live || g_x_live; }   // Custom or one of your stations plays in your car

uint32_t station_joaat(const std::string& s)
{
    uint32_t h = 0;
    for (char c : s) {
        if (c >= 'A' && c <= 'Z') c = char(c + 32);
        h += (uint8_t)c;
        h += h << 10;
        h ^= h >> 6;
    }
    h += h << 3;
    h ^= h >> 11;
    h += h << 15;
    return h;
}

// What a station plays, from its station.ini source = / link = (chunk C): its songs, a streaming app or a link.
void classify_station(ExtraStation& s)
{
    std::string kind;
    for (char c : s.source) if (c != ' ' && c != '\t') kind += (c >= 'A' && c <= 'Z') ? char(c + 32) : c;
    s.src = {};
    auto has = [](const std::string& u, const char* what) { return u.find(what) != std::string::npos; };
    if (kind == "spotify") s.src.media = 1;
    else if (kind == "apple" || kind == "applemusic") s.src.media = 2;
    else if (kind == "tidal") s.src.media = 3;
    else if (kind == "mediaapp" || kind == "media") s.src.media = 4;   // any app or browser tab Windows lists (#113)
    else if (kind.rfind("stream:", 0) == 0) {   // an internet radio stream (#112), played live by ffmpeg
        std::string url = trim(s.source.substr(s.source.find(':') + 1));
        if (fm::menu::stream_url(url).empty()) logf("stations: %s has a stream that isn't a link: %s; it plays its songs", s.name.c_str(), url.c_str());
        else { s.src.url = url; s.src.live_ffmpeg = true; }
    }
    else if (kind == "youtube") {
        if (s.link.empty()) logf("stations: %s says source = youtube but has no link = ...; it plays its songs", s.name.c_str());
        else { s.src.url = s.link; s.src.youtube = true; }
    } else if (kind.rfind("http://", 0) == 0 || kind.rfind("https://", 0) == 0) {
        std::string url = s.source;
        while (!url.empty() && (url.front() == ' ' || url.front() == '\t')) url.erase(url.begin());
        while (!url.empty() && (url.back() == ' ' || url.back() == '\t')) url.pop_back();
        s.src.url = url;
        // YouTube and SoundCloud links come through yt-dlp; any other link is an internet radio stream (#112).
        s.src.youtube = !fm::menu::link_url(url).empty() || has(kind, "youtube.com/") || has(kind, "youtu.be/");
        s.src.live_ffmpeg = !s.src.youtube;
    } else if (kind.rfind("plex:", 0) == 0 || kind.rfind("subsonic:", 0) == 0) {
        // A Plex / Subsonic source (as source_key writes it): its songs come from the server's list (take_server_lists).
        std::string url = s.source;
        while (!url.empty() && (url.front() == ' ' || url.front() == '\t')) url.erase(url.begin());
        while (!url.empty() && (url.back() == ' ' || url.back() == '\t')) url.pop_back();
        s.src.url = url;
        s.src.youtube = true;   // songs come in a list, like a YouTube playlist's
    } else if (!kind.empty() && kind != "local") {
        logf("stations: %s has an unknown source = %s; it plays its songs", s.name.c_str(), s.source.c_str());
    }
    s.streaming = s.src.media != 0 || !s.src.url.empty();
}

bool server_source(const fm::Station& st) { return st.url.rfind("plex:", 0) == 0 || st.url.rfind("subsonic:", 0) == 0; }
// Plex / Subsonic sources of Custom's that are stations of their own: Custom's source -> the station (g_extras index).
std::map<int, std::pair<int, int>> g_server_x;
std::atomic<bool> g_world_dirty{false};   // a station's world settings changed on the Stations page   // -> {station (g_extras index), its source there (a group's member)}

// A source as station.ini writes it: spotify / apple / tidal, or its link.
std::string source_key(const fm::Station& st)
{
    if (st.media == 1) return "spotify";
    if (st.media == 2) return "apple";
    if (st.media == 3) return "tidal";
    if (st.media == 4) return "mediaapp";
    if (st.live_ffmpeg) return "stream:" + st.url;   // an internet radio stream (streams.txt, #112)
    return st.url;
}

// A folder name for a source's station: its name without the characters Windows doesn't allow, not taken yet.
std::wstring station_folder_for(const std::wstring& root, const std::string& name)
{
    std::wstring base;
    for (wchar_t c : widen(name)) base += (c < 32 || wcschr(L"\\/:*?\"<>|", c)) ? L'_' : c;
    while (!base.empty() && (base.back() == L' ' || base.back() == L'.')) base.pop_back();
    if (base.empty()) base = L"Station";
    std::wstring dir = root + L"\\" + base;
    for (int n = 2; GetFileAttributesW(dir.c_str()) != INVALID_FILE_ATTRIBUTES && n < 100; ++n)
        dir = root + L"\\" + base + L" " + std::to_wstring(n);
    return dir;
}

// A station folder's settings file: group.ini for a group folder, else station.ini.
std::wstring ini_of(const std::wstring& dir)
{
    const std::wstring g = dir + L"\\group.ini";
    return GetFileAttributesW(g.c_str()) != INVALID_FILE_ATTRIBUTES ? g : dir + L"\\station.ini";
}

// The stations of your own (switch on): one per folder in <dir>\stations, and one per source turned on for Custom
// (`autos`: Spotify, Apple Music, TIDAL, each YouTube or stream link). A source's station keeps its folder (made the
// first time, station.ini auto = 1 and its source), found again by its source; such a folder stays hidden while its
// source is turned off. Every station has a permanent id (a folder without one gets the lowest free id from 2 on,
// written to its station.ini), a name (station.ini's name=, else the folder's), a logo and its songs. Sorted by id.
void find_extra_stations(const std::wstring& dir, const std::vector<AutoSource>& autos)
{
    const std::wstring root = dir + L"\\stations";
    CreateDirectoryW(root.c_str(), nullptr);
    rename_station_folders(root);
    move_group_folders(root);
    std::vector<ExtraStation> found;
    std::vector<std::wstring> group_dirs;   // the group folders (names below stations\)
    auto lower_key = [](const std::wstring& n) { std::string k; for (char c : narrow(n)) k += (c >= 'A' && c <= 'Z') ? char(c + 32) : c; return k; };
    auto read_folder = [&](const std::wstring& n) {   // n: below stations\ ("Rock\\Classic" for a station in a group)
        ExtraStation s;
        s.dir = root + L"\\" + n;
        const size_t cut = n.find_last_of(L'\\');
        const std::wstring leaf = cut == std::wstring::npos ? n : n.substr(cut + 1);
        const std::wstring ini = s.dir + L"\\station.ini";
        wchar_t buf[256] = {};
        GetPrivateProfileStringW(L"station", L"name", leaf.c_str(), buf, 256, ini.c_str());
        s.name = narrow(buf);
        if (s.name.empty()) s.name = narrow(leaf);
        s.id = (int)GetPrivateProfileIntW(L"station", L"id", 0, ini.c_str());
        s.is_auto = GetPrivateProfileIntW(L"station", L"auto", 0, ini.c_str()) != 0;
        s.shuffle = (int)GetPrivateProfileIntW(L"station", L"shuffle", -1, ini.c_str());
        if (s.shuffle > 1) s.shuffle = 1;
        s.volume = (int)GetPrivateProfileIntW(L"station", L"volume", -1, ini.c_str());
        if (cut == std::wstring::npos && GetPrivateProfileIntW(L"station", L"rename_folder", 0, ini.c_str()) && widen(s.name) != leaf)
            s.rename_to = s.name;
        if (s.volume > 100) s.volume = 100;
        {
            wchar_t g[128] = {};
            GetPrivateProfileStringW(L"station", L"world_genre", L"", g, 128, ini.c_str());
            s.world_genre = trim(narrow(g));
            s.world_share = (int)GetPrivateProfileIntW(L"station", L"world_share", -1, ini.c_str());
            if (s.world_share > 100) s.world_share = 100;
        }
        s.on_wheel = GetPrivateProfileIntW(L"station", L"on_wheel", 1, ini.c_str()) != 0;
        s.position = (int)GetPrivateProfileIntW(L"station", L"position", 0, ini.c_str());
        if (s.position < 0 || s.position > 999) s.position = 0;
        wchar_t src[1024] = {}, link[1024] = {};
        GetPrivateProfileStringW(L"station", L"source", L"", src, 1024, ini.c_str());
        GetPrivateProfileStringW(L"station", L"link", L"", link, 1024, ini.c_str());
        s.source = narrow(src);
        s.link = narrow(link);
        classify_station(s);
        return s;
    };
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((root + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring n = fd.cFileName;
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || n == L"." || n == L"..") continue;
            if (GetFileAttributesW((root + L"\\" + n + L"\\group.ini").c_str()) == INVALID_FILE_ATTRIBUTES) {
                found.push_back(read_folder(n));
                continue;
            }
            // A group folder: each subfolder is a station in it.
            group_dirs.push_back(n);
            WIN32_FIND_DATAW gd;
            HANDLE gh = FindFirstFileW((root + L"\\" + n + L"\\*").c_str(), &gd);
            if (gh == INVALID_HANDLE_VALUE) continue;
            do {
                const std::wstring m = gd.cFileName;
                if (!(gd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || m == L"." || m == L"..") continue;
                ExtraStation s = read_folder(n + L"\\" + m);
                s.group = lower_key(n);
                found.push_back(std::move(s));
            } while (FindNextFileW(gh, &gd));
            FindClose(gh);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    std::sort(found.begin(), found.end(), [](const ExtraStation& a, const ExtraStation& b) { return a.dir < b.dir; });
    // Each source turned on: its station (its folder found by its source, or made now).
    for (const AutoSource& a : autos) {
        const std::string key = source_key(a.st);
        if (key.empty()) continue;
        size_t at = found.size();
        for (size_t k = 0; k < found.size(); ++k)
            if (found[k].custom_index < 0 && found[k].streaming && source_key(found[k].src) == key) { at = k; break; }
        if (at == found.size()) {
            const std::wstring sdir = station_folder_for(root, narrow(a.st.name));
            CreateDirectoryW(sdir.c_str(), nullptr);
            const std::wstring ini = sdir + L"\\station.ini";
            WritePrivateProfileStringW(L"station", L"source", widen(key).c_str(), ini.c_str());
            WritePrivateProfileStringW(L"station", L"auto", L"1", ini.c_str());
            found.push_back(read_folder(sdir.substr(root.size() + 1)));
            logf("stations: %s gets a station of its own (folder %s made)", narrow(a.st.name).c_str(), narrow(sdir).c_str());
        }
        found[at].custom_index = a.custom_index;
    }
    // A source's station whose source is turned off: hidden (its folder, id, logo and settings are kept).
    found.erase(std::remove_if(found.begin(), found.end(), [](const ExtraStation& s) {
        if (!s.is_auto || s.custom_index >= 0) return false;
        logf("stations: %s is hidden: its source (%s) is turned off", s.name.c_str(), s.source.c_str());
        return true;
    }), found.end());
    std::set<int> used;
    for (auto& s : found) {
        if (s.id >= 2 && s.id <= 9999 && !used.count(s.id)) used.insert(s.id);
        else s.id = 0;
    }
    // The groups' numbers already in their group.ini are taken too, before any new number is given out: a new
    // station or group must never take a number a group already has (a new group sorted first did, and moved it).
    std::vector<int> group_ids;
    for (const std::wstring& n : group_dirs) {
        int id = (int)GetPrivateProfileIntW(L"station", L"id", 0, (root + L"\\" + n + L"\\group.ini").c_str());
        if (id >= 2 && id <= 9999 && !used.count(id)) used.insert(id);
        else id = 0;
        group_ids.push_back(id);
    }
    for (auto& s : found) {
        if (s.id) continue;
        int id = 2;
        while (used.count(id)) ++id;
        s.id = id;
        used.insert(id);
        WritePrivateProfileStringW(L"station", L"id", std::to_wstring(id).c_str(), (s.dir + L"\\station.ini").c_str());
        logf("stations: %s gets the permanent id %d (written to its station.ini)", narrow(s.dir).c_str(), id);
    }
    // The groups: one station each, with a number of its own (in group.ini) and its settings there.
    for (size_t gi = 0; gi < group_dirs.size(); ++gi) {
        const std::wstring& n = group_dirs[gi];
        ExtraStation g;
        g.is_group = true;
        g.dir = root + L"\\" + n;
        g.group = lower_key(n);
        const std::wstring ini = g.dir + L"\\group.ini";
        wchar_t buf[256] = {};
        GetPrivateProfileStringW(L"station", L"name", n.c_str(), buf, 256, ini.c_str());
        g.name = trim(narrow(buf));
        if (g.name.empty()) g.name = narrow(n);
        g.id = group_ids[gi];
        if (!g.id) {
            int id = 2;
            while (used.count(id)) ++id;
            g.id = id;
            WritePrivateProfileStringW(L"station", L"id", std::to_wstring(id).c_str(), ini.c_str());
            logf("stations: group %s gets the permanent id %d (written to its group.ini)", narrow(n).c_str(), id);
        }
        used.insert(g.id);
        g.shuffle = std::min(1, (int)GetPrivateProfileIntW(L"station", L"shuffle", -1, ini.c_str()));
        g.volume = std::min(100, (int)GetPrivateProfileIntW(L"station", L"volume", -1, ini.c_str()));
        wchar_t wg[128] = {};
        GetPrivateProfileStringW(L"station", L"world_genre", L"", wg, 128, ini.c_str());
        g.world_genre = trim(narrow(wg));
        g.world_share = std::min(100, (int)GetPrivateProfileIntW(L"station", L"world_share", -1, ini.c_str()));
        g.on_wheel = GetPrivateProfileIntW(L"station", L"on_wheel", 1, ini.c_str()) != 0;
        g.position = std::clamp((int)GetPrivateProfileIntW(L"station", L"position", 0, ini.c_str()), 0, 999);
        found.push_back(std::move(g));
    }
    std::sort(found.begin(), found.end(), [](const ExtraStation& a, const ExtraStation& b) { return a.id < b.id; });
    g_start_wheel.clear();
    for (const ExtraStation& s : found) g_start_wheel[s.dir] = {s.on_wheel, s.position};
    // Hidden by its station.ini (on_wheel = 0): kept, and listed on the Stations page.
    g_hidden.clear();
    found.erase(std::remove_if(found.begin(), found.end(), [](const ExtraStation& s) {
        if (s.on_wheel) return false;
        g_hidden.emplace_back(s.name, s.dir);
        logf("stations: \"%s\" is hidden (on_wheel = 0 in its station.ini)", s.name.c_str());
        return true;
    }), found.end());
    // Groups: the stations in a group folder go into the group's station (in their number order).
    {
        std::vector<ExtraStation> merged;
        std::map<std::string, size_t> at;   // group folder (lower case) -> the group's place in merged
        for (ExtraStation& s : found)
            if (s.is_group) { at[s.group] = merged.size(); merged.push_back(std::move(s)); }
        for (ExtraStation& s : found) {
            if (s.is_group) continue;
            if (s.group.empty()) { merged.push_back(std::move(s)); continue; }
            const auto it = at.find(s.group);
            if (it == at.end()) continue;
            std::wstring logo;
            for (const wchar_t* f : {L"logo.png", L"logo.jpg", L"logo.jpeg", L"logo.bmp"})
                if (GetFileAttributesW((s.dir + L"\\" + f).c_str()) != INVALID_FILE_ATTRIBUTES) { logo = s.dir + L"\\" + f; break; }
            merged[it->second].members.push_back({s.name, s.dir, s.src, {}, s.streaming, s.custom_index, logo, s.shuffle, s.volume});
        }
        // A group hidden in its group.ini (on_wheel = 0), or with no stations in it: not on the wheel.
        merged.erase(std::remove_if(merged.begin(), merged.end(), [](const ExtraStation& g) {
            if (!g.is_group) return false;
            if (g.members.empty()) { logf("stations: group folder %s has no station folders in it; not on the wheel", narrow(g.dir).c_str()); return true; }
            if (g.on_wheel) return false;
            g_hidden.emplace_back(g.name, g.dir);
            logf("stations: group \"%s\" is hidden (on_wheel = 0 in its group.ini)", g.name.c_str());
            return true;
        }), merged.end());
        std::sort(merged.begin(), merged.end(), [](const ExtraStation& a, const ExtraStation& b) { return a.id < b.id; });
        for (ExtraStation& g : merged) {
            if (g.members.empty()) continue;
            g.streaming = true;
            for (const auto& m : g.members) if (!m.streaming) g.streaming = false;
            std::string list;
            for (const auto& m : g.members) list += (list.empty() ? "" : ", ") + m.name;
            logf("stations: group \"%s\": %zu station(s) in one (%s); the source button switches between them", g.name.c_str(),
                 g.members.size(), list.c_str());
        }
        found = std::move(merged);
    }
    // The order on the wheel: a station with position = N takes the Nth place among yours (the first free one from there
    // if two ask for it), the others fill the places left, by number.
    {
        const size_t n = found.size();
        std::vector<int> slot(n, -1);
        std::vector<size_t> placed;
        for (size_t k = 0; k < n; ++k) if (found[k].position > 0) placed.push_back(k);
        std::stable_sort(placed.begin(), placed.end(), [&](size_t a, size_t b) { return found[a].position < found[b].position; });
        for (size_t k : placed) {
            size_t p = std::min<size_t>((size_t)found[k].position - 1, n - 1);
            while (p < n && slot[p] >= 0) ++p;
            if (p == n) { p = 0; while (slot[p] >= 0) ++p; }
            slot[p] = (int)k;
        }
        size_t next = 0;
        for (size_t k = 0; k < n; ++k) {
            if (found[k].position > 0) continue;
            while (slot[next] >= 0) ++next;
            slot[next] = (int)k;
        }
        if (!placed.empty()) {
            std::vector<ExtraStation> ordered;
            ordered.reserve(n);
            for (int k : slot) ordered.push_back(std::move(found[(size_t)k]));
            found = std::move(ordered);
            for (size_t p = 0; p < n; ++p)
                if (found[p].position > 0)
                    logf("stations: \"%s\" is number %zu of your stations on the wheel (position = %d)", found[p].name.c_str(), p + 1,
                         found[p].position);
        }
    }
    fm::wheel_window_hook(&logf);
    const size_t limit = (size_t)std::clamp(g_cfg.station_limit, 0, fm::wheel_station_room());
    g_left_out.clear();
    if (found.size() > limit) {
        logf("stations: %zu stations; the wheel takes %zu (the first in wheel order), the rest are left out", found.size(), limit);
        for (size_t k = limit; k < found.size(); ++k) {
            g_left_out.emplace_back(found[k].name, found[k].dir);
            logf("stations: \"%s\" (number %d) is not on the wheel: no room", found[k].name.c_str(), found[k].id);
        }
        found.resize(limit);
    }
    for (auto& s : found) {
        s.hash = station_joaat("VIP_RADIO_CUSTOM" + std::to_string(s.id));
        for (const wchar_t* f : {L"logo.png", L"logo.jpg", L"logo.jpeg", L"logo.bmp"}) {
            const std::wstring p = s.dir + L"\\" + f;
            if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) { s.logo = p; break; }
        }
        if (s.logo.empty())   // a group without a logo of its own: its first station's
            for (const auto& m : s.members)
                if (!m.logo.empty()) {
                    s.logo = m.logo;
                    logf("stations: group \"%s\" has no logo.png; it uses %s's", s.name.c_str(), m.name.c_str());
                    break;
                }
        s.src.name = widen(s.name);
        if (!s.members.empty()) {
            for (auto& m : s.members) if (!m.streaming) scan_music(m.dir, m.files);
        } else if (!s.streaming) scan_music(s.dir, s.files);
    }
    g_extras = std::move(found);
}

// Every station id the plugin has handed out (stations\used-ids.txt, plus the ids in any station.ini): the ones not on
// the wheel now become g_absent_hashes. Called at startup whether Separate stations is on or off.
void collect_absent_stations(const std::wstring& dir)
{
    const std::wstring root = dir + L"\\stations";
    const std::wstring file = root + L"\\used-ids.txt";
    std::set<int> known;
    if (FILE* f = _wfopen(file.c_str(), L"r")) {
        char line[256];
        while (fgets(line, sizeof line, f)) {
            const int id = atoi(line);
            if (id >= 2 && id <= 9999) known.insert(id);
        }
        fclose(f);
    }
    const size_t before = known.size();
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((root + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring n = fd.cFileName;
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || n == L"." || n == L"..") continue;
            const int id = (int)GetPrivateProfileIntW(L"station", L"id", 0, ini_of(root + L"\\" + n).c_str());
            if (id >= 2 && id <= 9999) known.insert(id);
            if (GetFileAttributesW((root + L"\\" + n + L"\\group.ini").c_str()) != INVALID_FILE_ATTRIBUTES) {   // the stations in a group
                WIN32_FIND_DATAW gd;
                HANDLE gh = FindFirstFileW((root + L"\\" + n + L"\\*").c_str(), &gd);
                if (gh != INVALID_HANDLE_VALUE) {
                    do {
                        const std::wstring m = gd.cFileName;
                        if (!(gd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || m == L"." || m == L"..") continue;
                        const int mid = (int)GetPrivateProfileIntW(L"station", L"id", 0, (root + L"\\" + n + L"\\" + m + L"\\station.ini").c_str());
                        if (mid >= 2 && mid <= 9999) known.insert(mid);
                    } while (FindNextFileW(gh, &gd));
                    FindClose(gh);
                }
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    for (const auto& s : g_extras) known.insert(s.id);
    if (known.size() != before && !known.empty()) {
        CreateDirectoryW(root.c_str(), nullptr);
        if (FILE* f = _wfopen(file.c_str(), L"w")) {
            fputs("; Every station number the radio mod has used. It keeps a save safe when a station is gone:\n"
                  "; a car tuned to a missing station plays Custom. Please don't edit or delete this file.\n", f);
            for (int id : known) fprintf(f, "%d\n", id);
            fclose(f);
        }
    }
    g_absent_hashes.clear();
    for (int id : known) {
        bool shown = false;
        for (const auto& s : g_extras) shown = shown || s.id == id;
        if (!shown) g_absent_hashes.push_back(station_joaat("VIP_RADIO_CUSTOM" + std::to_string(id)));
    }
    if (!g_absent_hashes.empty())
        logf("stations: %zu station number(s) not on the wheel now (hidden or removed); a car or save tuned to one plays Custom",
             g_absent_hashes.size());
}

// A station of your own without songs plays Custom's music: here it counts as Custom.
uint32_t station_as_custom(uint32_t h)
{
    for (size_t i = 0; i < g_extras.size(); ++i)
        if (h == g_extras[i].hash) return g_xeng[i] ? h : fm::kCustomHash;
    return h;
}
const ExtraStation* extra_by_hash(uint32_t h)
{
    for (const auto& s : g_extras)
        if (h == s.hash) return &s;
    return nullptr;
}
fm::Lyrics g_lyrics;
fm::CoverArt g_cover;
// Repeat the song playing now (or stop repeating it): repeat_count more times, 0 = until stopped.
// how: what asked for it, for the log ("held on the wheel", "shortcut").
void toggle_repeat(const char* how)
{
    const int n = g_cfg.repeat_count;
    bool on;
    fm::RadioEngine& e = cur_engine();   // the station you're on (chunk B)
    if (e.media_source(e.station_index())) {
        // Spotify, Apple Music, TIDAL: the controller takes the app back to the song's start before it ends.
        on = !fm::spotify_state().repeat;
        fm::spotify_repeat(on, n);
    } else {
        on = !e.repeat();
        e.set_repeat_count(n);
        e.set_repeat(on);
    }
    logf("custom-radio: repeat %s (%d time(s), 0 = until stopped; %s)", on ? "on for this song" : "off", n, how);
    note(!on ? "Repeat off"
             : n == 0 ? "Repeating this song"
             : n == 1 ? "This song plays once more"
                      : "This song plays " + std::to_string(n) + " more times");
}

// Prefer provider identity. Older state files have only a name and index; keep
// the indexed match when two sources have the same name, never the last match.
static int initial_source(const std::vector<fm::Station>& stations, bool wait_servers) {
    pending_source.clear();
    const int n=int(stations.size());
    const bool in_range=g_saved_station>=0 && g_saved_station<n;
    if(!g_saved_id.empty()){
        for(int i=0;i<n;++i) if(source_ids[i]==g_saved_id) return i;
        if((wait_servers && server_source(g_saved_id)) || g_saved_id=="local")
            pending_source=g_saved_id;
    } else {
        if(g_saved_source.empty() && !in_range)return 0;
        if(in_range && (g_saved_source.empty() || narrow(stations[g_saved_station].name)==g_saved_source))
            return g_saved_station;
        for(int i=0;i<n;++i)
            if(!g_saved_source.empty() && narrow(stations[i].name)==g_saved_source)return i;
        if(wait_servers && !g_saved_source.empty())pending_source="legacy:"+g_saved_source;
        else if(in_range)return g_saved_station;
    }
    // A missing playlist should not implicitly choose an external app.
    for(int i=0;i<n;++i) if(!stations[i].media)return i;
    return 0;
}
static void remember_source(){
    pending_source.clear(); // an explicit switch always wins over delayed discovery
    g_saved_station=g_engine.station_index();
    g_saved_source=narrow(g_engine.station_name(g_saved_station));
    g_saved_id=source_ids[g_saved_station];
    if(g_saved_id.empty() && g_saved_source=="Local Music")g_saved_id="local";
    save_state();
}
// Observing a speaker label or restoring a source is not playback intent.
static bool request_selected_player(bool explicit_request) {
    if (!explicit_request || !g_engine.request_media()) return false;
    // A removed local library or a delayed playlist may have left an app as
    // the only source. Explicitly tuning it supersedes the pending choice.
    if (!pending_source.empty()) remember_source();
    return true;
}
static void source_arrived(int i,const std::string& id) {
    if(i<0 || i>=int(source_ids.size()))return;
    source_ids[i]=id;
    if(!pending_source.empty()){
        if(pending_source!=id && pending_source!="legacy:"+narrow(g_engine.station_name(i)))return;
        if(g_engine.select_station(i))remember_source();
    } else if(i==g_engine.station_index() && g_saved_id!=id) {
        // A named Plex or Subsonic entry was resolved to its permanent server playlist key.
        remember_source();
    }
}

// ---- music folder watch: songs added to or removed from music\ are picked up without a restart ----
std::thread g_watch;
HANDLE g_watch_quit = nullptr;

// False while another program still has the file open for writing (a copy or download in progress).
bool file_ready(const std::wstring& p)
{
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return GetLastError() != ERROR_SHARING_VIOLATION;
    CloseHandle(h);
    return true;
}

std::atomic<bool> g_local_songs{false};   // the music folder has songs (set by watch_music)
bool g_has_local = false;                 // Custom has a Local Music source

void watch_folder(std::wstring dir, std::vector<std::wstring> known, fm::RadioEngine* eng)
{
    HANDLE ch = FindFirstChangeNotificationW(dir.c_str(), TRUE,
                                             FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
                                                 FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE);
    if (ch == INVALID_HANDLE_VALUE) {
        logf("custom-radio: can't watch %s; songs added now need a restart", narrow(dir).c_str());
        return;
    }
    DWORD timeout = 0; // scan after subscribing: the startup list predates the notification handle
    for (;;) {
        HANDLE hs[2] = {g_watch_quit, ch};
        const DWORD w = WaitForMultipleObjects(2, hs, FALSE, timeout);
        if (w == WAIT_OBJECT_0) break;
        if (w == WAIT_OBJECT_0 + 1) {   // something changed: wait until it's quiet for 2 s
            timeout = 2000;
            if (!FindNextChangeNotification(ch)) break;
            continue;
        }
        if (w != WAIT_TIMEOUT) break;
        std::vector<std::wstring> files;
        scan_music(dir, files);
        const std::unordered_set<std::wstring> had(known.begin(), known.end());
        std::vector<std::wstring> ready;
        bool busy = false;
        for (auto& f : files) {
            if (had.count(f) || file_ready(f)) ready.push_back(std::move(f));
            else busy = true;   // still being copied: look again in 2 s
        }
        timeout = busy ? 2000 : INFINITE;
        if (ready != known) {
            std::vector<std::wstring> added;
            for (const auto& f : ready)
                if (!had.count(f)) added.push_back(f);
            known = ready;
            fm::level_add_files(added);   // measured in the background before they come up
            if (!known.empty() && eng == &g_engine) g_local_songs = true;
            eng->set_files(std::move(ready));
        }
    }
    FindCloseChangeNotification(ch);
}
// Custom's music folder.
void watch_music(std::wstring dir, std::vector<std::wstring> known) { watch_folder(std::move(dir), std::move(known), &g_engine); }

// "RB + A", "D-pad Left", ... for the controls box.
// Which names the screen uses: the setting, or the controller in use (a PlayStation controller read
// directly wins, also under DSX; otherwise an Xbox-style controller means Xbox names).
// Which shortcuts the controls box lists: 0 = keys and buttons, 1 = keys only, 2 = buttons only.
int legend_device()
{
    if (g_cfg.controls_device == 3) return g_last_input.keyboard ? 1 : 2;
    return g_cfg.controls_device;
}

bool xbox_names()
{
    if (g_cfg.button_names == 1) return false;
    if (g_cfg.button_names == 2) return true;
    return g_pad_prompts.xbox;
}

std::string pad_name(WORD w, bool xb)
{
    struct Name { WORD bit; const char* ps; const char* xb; };
    static const Name kNames[] = {
        {XINPUT_GAMEPAD_LEFT_SHOULDER, "L1", "LB"},       {XINPUT_GAMEPAD_RIGHT_SHOULDER, "R1", "RB"},
        {XINPUT_GAMEPAD_BACK, "Create", "View"},          {XINPUT_GAMEPAD_START, "Options", "Menu"},
        {XINPUT_GAMEPAD_LEFT_THUMB, "L3", "LS"},          {XINPUT_GAMEPAD_RIGHT_THUMB, "R3", "RS"},
        {XINPUT_GAMEPAD_DPAD_UP, "D-pad Up", "D-pad Up"}, {XINPUT_GAMEPAD_DPAD_DOWN, "D-pad Down", "D-pad Down"},
        {XINPUT_GAMEPAD_DPAD_LEFT, "D-pad Left", "D-pad Left"}, {XINPUT_GAMEPAD_DPAD_RIGHT, "D-pad Right", "D-pad Right"},
        {XINPUT_GAMEPAD_A, "Cross", "A"}, {XINPUT_GAMEPAD_B, "Circle", "B"},
        {XINPUT_GAMEPAD_X, "Square", "X"}, {XINPUT_GAMEPAD_Y, "Triangle", "Y"},
    };
    std::string out;
    for (auto& n : kNames)
        if (w & n.bit) out += (out.empty() ? "" : " + ") + std::string(xb ? n.xb : n.ps);
    return out;
}
// Names for the controller in use (or the Controller icons setting).
std::string pad_name(WORD w) { return pad_name(w, xbox_names()); }

// Use the actual active bindings; the renderer chooses the corresponding glyphs.
std::vector<fm::ControlHint> controls_list(bool in_car_custom, bool speaker = false, int sources = g_engine.visible_count())
{
    const bool custom=in_car_custom || speaker;
    std::vector<fm::ControlHint> c;
    const int device=legend_device();
    auto bind=[&](std::string action,int key,std::string buttons){
        if(device==1)buttons.clear();
        if(device==2)key=0;
        if(key>0 || !buttons.empty())c.push_back({std::move(action),key>0?key_label(key):"",std::move(buttons)});
    };
    auto either=[](WORD a,WORD b){
        auto names=pad_name(a);
        if(b && b!=a)names+=(names.empty()?"":" / ")+pad_name(b);
        return names;
    };
    if(custom){
        bind("Play / pause",g_cfg.key_pause,pad_name(g_cfg.pad_pause));
        if(g_cfg.pad_wheel_pause && g_cfg.pad_wheel_pause!=g_cfg.pad_pause)
            bind(pause_shares_repeat()?std::string("Play / pause"):fm::hold_label("Play / pause",g_cfg.pause_hold_seconds),
                 0,pad_name(g_cfg.pad_wheel_pause));
        if(g_cfg.pad_wheel_hold_repeat)
            bind(fm::hold_label("Repeat song",g_cfg.repeat_hold_seconds),0,pad_name(g_cfg.pad_wheel_hold_repeat));
        bind("Next song",g_cfg.key_next_track,either(g_cfg.pad_wheel_next_track,g_cfg.pad_next_track));
        bind("Previous song",g_cfg.key_prev_track,either(g_cfg.pad_wheel_prev_track,g_cfg.pad_prev_track));
        bind("Seek forward",g_cfg.key_scrub_fwd,xbox_names()?"RT":"R2");
        bind("Seek back",g_cfg.key_scrub_back,xbox_names()?"LT":"L2");
    }
    const bool wheel=g_cfg.wheel_volume;
    bind("Volume up",custom?g_cfg.key_vol_up:0,either(wheel?g_cfg.pad_wheel_vol_up:0,custom?g_cfg.pad_vol_up:0));
    bind("Volume down",custom?g_cfg.key_vol_down:0,either(wheel?g_cfg.pad_wheel_vol_down:0,custom?g_cfg.pad_vol_down:0));
    if(custom && sources>1){
        bind("Next source",g_cfg.key_next,either(g_cfg.pad_wheel_source,g_cfg.pad_next));
        bind("Previous source",g_cfg.key_prev,pad_name(g_cfg.pad_prev));
        if(g_cfg.pad_wheel_hold_next_source)
            bind(fm::hold_label("Next source",g_cfg.source_hold_seconds),0,pad_name(g_cfg.pad_wheel_hold_next_source));
        if(g_cfg.pad_wheel_hold_prev_source)
            bind(fm::hold_label("Previous source",g_cfg.source_hold_seconds),0,pad_name(g_cfg.pad_wheel_hold_prev_source));
    }
    if(custom)bind("Toggle shuffle",g_cfg.key_shuffle,pad_name(g_cfg.pad_shuffle));
    if(custom && (g_cfg.key_repeat || g_cfg.pad_repeat))bind("Repeat song",g_cfg.key_repeat,pad_name(g_cfg.pad_repeat));
    if(!g_cfg.radio_off_mode)bind("Toggle Custom Radio",g_cfg.key_toggle,pad_name(g_cfg.pad_toggle));
    return c;
}
bool g_engine_started = false;
vise_handle_t g_tick{};
bool g_tick_registered = false;
EdgeKeys g_keys;

bool g_custom_on = false;              // hotkey mode toggle
bool g_user_paused = false;            // pause/play button

// Your pause holds until you press play, switch the music source or turn the radio back on:
// those mean you want to hear Custom again (it stayed silent before).
void resume_after_pause(const char* why)
{
    if (!g_user_paused) return;
    g_user_paused = false;
    logf("custom-radio: playing (%s)", why);
}
bool g_game_paused = false;            // pause menu (game timer stopped)
int32_t g_last_game_timer = 0;
double g_timer_still = 0.0;            // real seconds the game timer has not moved
int g_wheel_fails = 0;
int g_text_state = 0;                  // 0 = hook not installed, 1 = waiting for template, 2 = done
int g_text_tries = 0;
unsigned g_song_seq = 0;               // engine now-playing version last put on the wheel
bool g_song_logged = false;

// Cuts text to song_max_chars characters (UTF-8 aware), ending in "...".
std::string cut_text(std::string s)
{
    if (g_cfg.song_max_chars > 0) {
        size_t chars = 0, i = 0;
        for (; i < s.size(); ++i) {
            if (((unsigned char)s[i] & 0xC0) == 0x80) continue;   // UTF-8 continuation byte
            if (chars == (size_t)g_cfg.song_max_chars) break;
            ++chars;
        }
        if (i < s.size()) {
            s.resize(i);
            while (!s.empty() && s.back() == ' ') s.pop_back();
            s += "...";
        }
    }
    return s;
}

void replace_all(std::string& s, const std::string& from, const std::string& to)
{
    for (size_t p = 0; (p = s.find(from, p)) != std::string::npos; p += to.size()) s.replace(p, from.size(), to);
}

// Custom's wheel label from wheel_text: {station}, {title}, {artist}, {song}.
std::string wheel_label(const fm::NowPlaying& np)
{
    const std::string name = g_cfg.station_name.empty() ? std::string("Custom") : g_cfg.station_name;
    if (np.text.empty() || g_cfg.wheel_text.empty()) return name;
    std::string out = g_cfg.wheel_text;
    replace_all(out, "{station}", name);
    replace_all(out, "{title}", cut_text(np.title));
    replace_all(out, "{artist}", cut_text(np.artist));
    replace_all(out, "{song}", cut_text(np.text));
    // A file without an artist leaves a separator or line break dangling at the end: drop it.
    for (bool changed = true; changed;) {
        changed = false;
        while (!out.empty() && (out.back() == ' ' || out.back() == '|' || out.back() == '-')) { out.pop_back(); changed = true; }
        if (out.size() >= 3 && out.compare(out.size() - 3, 3, "~n~") == 0) { out.resize(out.size() - 3); changed = true; }
    }
    return out.empty() ? name : out;
}
constexpr uint32_t kTemplateLabel = 0xFD094486u;   // a real label, only read as a model
double g_wheel_retry = 0.0;
bool g_active = false;                 // Custom audio currently playing
vise::NativeHandle g_muted_veh{};      // vehicle whose radio we silenced
double g_mute_timer = 0.0;
uint32_t g_last_station_hash = 0xFFFFFFFFu;
bool g_logged_mute_result = false;

constexpr uint32_t kRadioOffHash = 0x077E9145u;   // joaat("OFF"), per VISE RE docs

bool same(const vise::NativeHandle& a, const vise::NativeHandle& b) { return a.lo == b.lo && a.hi == b.hi; }

// Game sound: Custom as a native station (real_station.cpp) playing from the music buffer (game_audio.cpp). If the
// game is not one the native station knows, Custom falls back to the plugin's own player.
bool hook_game_sound() { return fm::real_station_install(&logf) && fm::game_audio_install(&logf); }
// What depends on how Custom is heard: the copied station's songs, its first track list, Custom in the world.
// The stations of yours in the world: their genres and shares (after the general world settings).
void apply_world_own()
{
    std::vector<fm::WorldOwn> own;
    for (size_t i = 0; i < g_extras.size(); ++i) {
        const ExtraStation& s = g_extras[i];
        fm::wheel_set_extra_genre(int(i) + 1, s.world_genre.c_str());
        own.push_back({s.name, s.world_genre, s.world_share});
    }
    fm::world_mix_set_own(&logf, own);
}
void apply_game_sound()
{
    fm::wheel_set_silence(!g_game_sound);   // own player: the copied station is silent, the plugin plays your music
    fm::wheel_set_carrier(g_game_sound ? kVaultStation : 0);
    fm::wheel_set_world_genre(g_game_sound ? g_cfg.world_genre.c_str() : "none");
    fm::world_mix_set_shares(g_cfg.car_share, g_cfg.place_share);
    fm::world_mix_set_policy(&logf, g_game_sound ? g_cfg.world_genre.c_str() : "none", g_cfg.world_share,
                             g_cfg.wheel_mode);
    if (g_game_sound) apply_world_own();
}

// The first of your stations on the radio wheel now (its hash; 0: none).
uint32_t first_own_on_wheel()
{
    for (size_t i = 0; i < g_extras.size(); ++i) {
        const uintptr_t st = fm::wheel_native_station(int(i) + 1);
        if (st && fm::wheel_station_on_wheel(st)) return g_extras[i].hash;
    }
    return 0;
}
// This station of the mod's (Custom or one of yours) is on the radio wheel now: it can be tuned.
bool on_wheel_now(uint32_t h)
{
    if (!h) return false;
    if (h == fm::kCustomHash) return !fm::wheel_custom_hidden() && fm::wheel_custom_on_wheel();
    for (size_t i = 0; i < g_extras.size(); ++i)
        if (g_extras[i].hash == h) {
            const uintptr_t st = fm::wheel_native_station(int(i) + 1);
            return st && fm::wheel_station_on_wheel(st);
        }
    return false;
}
std::string station_label(uint32_t h)
{
    if (h == fm::kCustomHash) return g_cfg.station_name.empty() ? std::string("Custom") : g_cfg.station_name;
    if (const ExtraStation* x = extra_by_hash(h)) return x->name;
    return "a station";
}
// Where double-tap D-pad Right tunes (0: nowhere). The station chosen in the Stations tab (double_tap_station), or
// your previous station: the one of yours you were on before this one (from a game station: the last of yours you
// were on). One that is not on the wheel now is skipped: then Custom, or your first station.
uint32_t double_tap_target(uint32_t now)
{
    const std::string& pick = g_cfg.double_tap_station;
    if (!pick.empty() && upper(pick) != "PREVIOUS") {
        const uint32_t h = (uint32_t)strtoul(pick.c_str(), nullptr, 16);
        if (on_wheel_now(h)) return h;
    }
    const uint32_t prev = now && now == g_tap_last ? g_tap_prev : g_tap_last;
    if (on_wheel_now(prev)) return prev;
    if (on_wheel_now(fm::kCustomHash)) return fm::kCustomHash;
    return first_own_on_wheel();
}

// Custom on the radio wheel (Stations tab, show_custom): with Multiple stations running, Custom can leave the wheel
// while the game runs. The game's own LOCK_RADIO_STATION takes it off (the game rebuilds the wheel about a second
// later; a car on Custom moves on to another station) and _UNLOCK_RADIO_STATION puts it back. Custom stays built
// the whole time, so whatever falls back to Custom (a station that went missing, a save) still finds it. Only while
// one of your stations is on the wheel: the wheel is never left with none of the mod's stations.
void custom_wheel_tick(const vise::game::NativeInvoker& inv)
{
    static bool s_locked = false;
    static uint64_t s_at = 0;
    static int s_said = 0;   // (a lock the game doesn't take is tried every 3 s: logged only so often)
    const bool hide = g_cfg.wheel_mode && !g_extras.empty() && !g_cfg.show_custom &&
                      (s_locked || first_own_on_wheel() != 0);
    fm::wheel_set_custom_hidden(hide);
    fm::world_mix_set_custom_off(&logf, hide);
    if (!fm::wheel_custom_built()) return;
    const uint64_t now = GetTickCount64();
    if (now - s_at < 3000) return;   // (the wheel's rebuild takes about a second)
    const bool on = fm::wheel_custom_on_wheel();
    if (hide && on) {
        const bool ok = inv.invoke_void(N::AUDIO::LOCK_RADIO_STATION, fm::kCustomHash);
        s_at = now;
        s_locked = s_locked || ok;
        if (s_said++ < 12)
            logf("stations: Custom %s", ok ? "taken off the radio wheel (Custom on the radio wheel: off)" : "could not be taken off the wheel");
    } else if (!hide && s_locked) {
        if (on) { s_locked = false; return; }
        const bool ok = inv.invoke_void(N::AUDIO::_UNLOCK_RADIO_STATION, fm::kCustomHash);
        s_at = now;
        if (ok) s_locked = false;
        if (s_said++ < 12) logf("stations: Custom %s", ok ? "back on the radio wheel" : "could not be put back on the wheel");
    }
}

void set_vehicle_radio_volume(const vise::game::NativeInvoker& inv, const vise::NativeHandle& veh, float v)
{
    if (!veh.valid()) return;
    // 3rd argument false: the override is owned like a script's (true used a global owner id
    // and had no audible effect on the game stations).
    const auto r = inv.try_call<bool>(N::AUDIO::_SET_ENTITY_RADIO_VOLUME, veh, v, false);
    static float last = -1.f;
    if (!g_logged_mute_result || v != last) {
        last = v;
        logf("custom-radio: _SET_ENTITY_RADIO_VOLUME(%.1f) -> %s", v, r.has_value() ? (*r ? "true" : "false") : "call failed");
        g_logged_mute_result = true;
    }
}

// ---- YouTube links: youtube.txt, also edited while the game runs ----------------------------------
std::vector<std::string> g_yt_known;   // links on Custom (in youtube.txt)

// ---- Your sources (Music sources tab): every source can be switched off ----
// Off: not one of Custom's sources, and with Multiple stations no station of its own (from the next start). Kept in
// sources-off.txt by the sources' own ids (opaque: no links, addresses or names). The apps keep their own switches.
std::set<std::string> g_sources_off;
std::set<int> g_moved_sources;   // Custom's sources that are stations of their own (Multiple stations), from the start
void load_sources_off()
{
    g_sources_off.clear();
    std::string t;
    if (!fm::menu::read_file(g_dir + L"\\sources-off.txt", t)) return;
    size_t at = 0;
    while (at < t.size()) {
        size_t end = t.find('\n', at);
        if (end == std::string::npos) end = t.size();
        const std::string id = trim(t.substr(at, end - at));
        if (!id.empty() && id[0] != '#') g_sources_off.insert(id);
        at = end + 1;
    }
}
bool save_sources_off()
{
    std::string t = "# GTA6 Custom Radio: the sources you switched off (Custom Radio Settings > Music sources > Your sources)\n";
    for (const auto& id : g_sources_off) t += id + "\n";
    const std::wstring path = g_dir + L"\\sources-off.txt";
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD n = 0;
    const bool ok = WriteFile(h, t.data(), (DWORD)t.size(), &n, nullptr) && n == t.size();
    CloseHandle(h);
    return ok;
}
bool app_source(const std::string& id) { return id == "spotify" || id == "apple" || id == "tidal" || id == "media"; }
// Takes a source off Custom (or puts it back), keeping at least one: with none left, Local Music comes back.
void set_custom_source_off(int i, bool off)
{
    if (off && !g_engine.station_off(i) && g_engine.visible_count() == 1 && !g_has_local)
        g_has_local = g_engine.add_station({L"Local Music", ""}) >= 0;
    if (off && !g_engine.station_off(i) && g_engine.visible_count() == 1) return;   // the last one stays
    g_engine.set_station_off(i, off);
}
// What the Your sources page lists: Custom's sources (not the apps, not links taken out of youtube.txt).
std::vector<fm::menu::SourceRow> menu_sources()
{
    std::set<std::string> links;
    for (const auto& k : g_yt_known) links.insert(source_key("yt:", k));
    std::vector<fm::menu::SourceRow> out;
    std::set<std::string> listed;
    const int n = (int)g_engine.station_count();
    for (int i = 0; i < n && i < (int)source_ids.size(); ++i) {
        const std::string& id = source_ids[i];
        if (id.empty() || app_source(id) || !listed.insert(id).second) continue;
        if (id.starts_with("yt:") && !links.count(id)) continue;   // taken out of youtube.txt
        fm::menu::SourceRow r;
        r.id = id;
        r.label = narrow(g_engine.station_name(i));
        std::string what = id == "local" ? "Your music folder." : id.starts_with("yt:") ? "A YouTube, YouTube Music or SoundCloud link."
                         : id.starts_with("stream:") ? "An internet radio stream (streams.txt)."
                         : (!plex_scope.empty() && id.starts_with(plex_scope)) ? "A Plex playlist."
                         : (!subsonic_scope.empty() && id.starts_with(subsonic_scope)) ? "A Subsonic playlist." : "A music source.";
        if (r.label.empty()) r.label = id == "local" ? "Local Music" : "Source " + std::to_string(i + 1);
        r.on = !g_sources_off.count(id);
        r.help = what + "\n\nOff: it isn't one of Custom's sources" +
                 std::string(g_started_separate ? ", and it doesn't get a station of its own (the next time the game starts)."
                                                : ". With Multiple stations, it doesn't get a station of its own either.") +
                 " Its music, link or playlist is kept.";
        if (g_moved_sources.count(i)) r.help += "\n\nNow a station of its own: a change here applies the next time the game starts.";
        out.push_back(std::move(r));
    }
    return out;
}
std::string menu_source_set(const std::string& id, bool on)
{
    if (id.empty() || app_source(id)) return {};
    if (on ? !g_sources_off.erase(id) : !g_sources_off.insert(id).second) return {};   // no change
    if (!save_sources_off()) return "Could not save the change.";
    bool moved = false, live = false;
    for (int i = 0; i < (int)g_engine.station_count() && i < (int)source_ids.size(); ++i) {
        if (source_ids[i] != id) continue;
        if (g_moved_sources.count(i)) { moved = true; continue; }   // a station of its own: it stays off Custom
        set_custom_source_off(i, !on);
        live = true;
    }
    logf("custom-radio: source %s switched %s (Your sources)", id.c_str(), on ? "on" : "off");
    if (moved) return on ? "On. Its station comes back the next time the game starts." : "Off. Its station goes the next time the game starts.";
    if (!live) return on ? "On." : "Off.";
    return on ? "On: one of Custom's sources again." : "Off: not one of Custom's sources now.";
}
struct YtAdded {
    std::string url, name;
    std::vector<fm::YtTrack> tracks;
    unsigned long long ticket = 0;
};
std::unordered_set<std::string> g_yt_failed; // tick-owned: resolution failed before an engine slot existed
unsigned long long g_yt_ticket = 0;
std::map<std::string, unsigned long long> g_yt_tickets;
std::map<std::string, int> g_yt_station;   // link -> its source on Custom (also once taken off)
unsigned long long g_yt_txt_time = 0;      // youtube.txt's last write time, to see edits
unsigned long long g_yt_txt_check = 0;

unsigned long long file_time(const std::wstring& path)
{
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) return 0;
    return (unsigned long long)fa.ftLastWriteTime.dwHighDateTime << 32 | fa.ftLastWriteTime.dwLowDateTime;
}
std::mutex g_yt_added_mu;
std::vector<YtAdded> g_yt_added;       // read by the YouTube thread, added to Custom on the next tick
int g_yt_reading = 0;                  // links being read

static int g_spotify_station = -1; // tick-owned, retained when hidden; never identify by display name
static int g_apple_station = -1;   // tick-owned, retained when hidden; never identify by display name
static int g_tidal_station = -1;   // same for the TIDAL source
static int g_media_station = -1;   // same for the "Media app" source (#113)
// Library sources cannot occupy the dedicated Spotify / Apple Music / TIDAL slots or the Local Music fallback.
static size_t library_slot_limit() {
    return fm::RadioEngine::kMaxStations-(g_spotify_station<0 ? 1 : 0)-(g_apple_station<0 ? 1 : 0)-(g_tidal_station<0 ? 1 : 0)-(g_media_station<0 ? 1 : 0)-(g_has_local ? 0 : 1);
}
bool can_add_nonlocal_source()
{
    return g_engine.station_count() < library_slot_limit();
}

fm::YtConfig yt_config()
{
    fm::YtConfig yc;
    yc.dir = g_data_dir;
    yc.auto_download = g_cfg.yt_auto_download;
    yc.auto_update = g_cfg.yt_auto_update;
    yc.cache_mb = g_cfg.yt_cache_mb;
    return yc;
}

static std::string youtube_status(const std::string &key) {
    if (g_yt_tickets.count(key)) return "Checking";
    if (g_yt_failed.count(key)) return "Failed";
    if (auto it=g_yt_station.find(key);it!=g_yt_station.end()) {
        if (g_engine.station_off(it->second)) return "Checking";
        switch(g_engine.track_list_state(it->second)) {
        case 1: return "Ready"; case 2: return "Failed"; default: return "Checking";
        }
    }
    return can_add_nonlocal_source() ? "Checking" : "No free slot";
}
static void queue_youtube_read(const fm::Station &s,bool retry_tools=false) {
    const auto key=youtube_key(s.url);
    if (g_yt_tickets.count(key)) return;
    if (!fm::yt_started()) fm::yt_start(&logf,yt_config(),{},[](int,std::vector<fm::YtTrack>){});
    ++g_yt_reading;
    const auto ticket=g_yt_tickets[key]=++g_yt_ticket;
    const auto given=narrow(s.name);
    fm::yt_add(s.url,[key,given,ticket](std::vector<fm::YtTrack> tracks,std::string name) {
        std::lock_guard<std::mutex> lk(g_yt_added_mu);
        g_yt_added.push_back({key,given.empty() ? std::move(name) : given,std::move(tracks),ticket});
    },retry_tools);
}
// On the game tick: links read since the last tick become music sources.
void take_added_youtube()
{
    std::vector<YtAdded> done;
    {
        std::lock_guard<std::mutex> lk(g_yt_added_mu);
        done.swap(g_yt_added);
    }
    for (auto& a : done) {
        --g_yt_reading;
        const auto request = g_yt_tickets.find(a.url);
        if (request == g_yt_tickets.end() || request->second != a.ticket) continue;
        g_yt_tickets.erase(request);
        if (a.tracks.empty()) {
            g_yt_failed.insert(a.url);
            note("That YouTube link didn't work (private, removed, or not a video / playlist)");
            continue;
        }
        g_yt_failed.erase(a.url);
        if (auto it=g_yt_station.find(a.url);it!=g_yt_station.end()) {
            g_engine.set_tracks(it->second,std::move(a.tracks)); // retry of a failed startup source
            continue;
        }
        fm::Station s;
        s.name = widen(a.name.empty() ? "YouTube " + std::to_string(g_yt_known.size()) : a.name);
        s.url = a.url;
        s.youtube = true;
        const int i = can_add_nonlocal_source() ? g_engine.add_station(s) : -1;
        if (i < 0) {
            note("Saved in youtube.txt. Restart after removing unused sources to free a slot.");
            continue;
        }
        const size_t n = a.tracks.size();
        source_ids[i]=youtube_id(a.url);
        g_yt_station[a.url] = i;
        g_engine.set_tracks(i, std::move(a.tracks));
        note("Added to Custom: " + narrow(s.name) + " (" + std::to_string(n) + (n == 1 ? " song)" : " songs)"));
    }
}

// youtube.txt edited while the game runs: a link taken out takes its source off Custom, a link put in
// is read and added (a link taken off earlier comes back as it was).
bool reload_youtube_txt()
{
    const std::wstring path = g_data_dir + L"\\youtube.txt";
    bool loaded = false;
    std::vector<fm::Station> list = load_youtube(path, &loaded);
    if (!loaded) return false; // a temporary sharing failure is not an empty list
    const int previously_playing = g_engine.station_index();
    std::vector<std::string> now;
    for (const auto& s : list) now.push_back(youtube_key(s.url));
    for (size_t k = 0; k < g_yt_known.size();) {
        const std::string url = g_yt_known[k];
        if (std::find(now.begin(), now.end(), url) != now.end()) { ++k; continue; }
        g_yt_tickets.erase(url);
        g_yt_failed.erase(url);
        g_yt_known.erase(g_yt_known.begin() + k);
        if (const auto it = g_yt_station.find(url); it != g_yt_station.end()) {
            if (!g_has_local && !g_engine.station_off(it->second) && g_engine.visible_count() == 1)
                g_has_local = g_engine.add_station({L"Local Music", ""}) >= 0;
            const std::string name = narrow(g_engine.station_name(it->second));
            g_engine.set_station_off(it->second, true);
            note("Removed from Custom: " + name);
            logf("youtube: '%s' was taken out of youtube.txt, so it's off Custom", name.c_str());
        }
    }
    for (const auto& s : list) {
        const auto key=youtube_key(s.url);
        if (std::find(g_yt_known.begin(),g_yt_known.end(),key)!=g_yt_known.end()) continue;
        g_yt_known.push_back(key);
        if (const auto it = g_yt_station.find(key); it != g_yt_station.end()) {
            g_engine.set_station_off(it->second, false);
            const std::string name = narrow(g_engine.station_name(it->second));
            note("Back on Custom: " + name);
            logf("youtube: '%s' is back in youtube.txt, so it's on Custom again", name.c_str());
            continue;
        }
        if (!can_add_nonlocal_source()) {
            note("Saved in youtube.txt. Restart after removing unused sources to free a slot.");
            continue;
        }
        note("Reading the new link in youtube.txt...");
        queue_youtube_read(s);
    }
    if (g_engine.station_index() != previously_playing) {
        remember_source();
        g_source_ms = GetTickCount64();
        if (g_cfg.now_playing && !g_user_paused) {
            g_np.source_switched(-1, g_engine.now_playing_seq(), g_source_ms);
        }
    }
    return true;
}

void check_youtube_txt()
{
    const unsigned long long now = GetTickCount64();
    if (now < g_yt_txt_check || g_data_dir.empty()) return;
    g_yt_txt_check = now + 1000;
    const unsigned long long t = file_time(g_data_dir + L"\\youtube.txt");
    if (!t || t == g_yt_txt_time) return;
    if (reload_youtube_txt()) g_yt_txt_time = t;
}

// ---- lists read from a music server (Plex, Subsonic): songs of a source, or a new source ("*") -------
struct ServerList {
    const char* server;   // "plex" or "subsonic"
    int slot;             // its source, or -1 = a playlist to add
    std::string name, id;
    std::vector<fm::YtTrack> tracks;
};
std::mutex g_server_lists_mu;
std::vector<ServerList> g_server_lists;   // put in by the server's thread, taken to Custom on the next tick
bool g_server_full_told = false;

// on_list for a server's start function. slots: per source asked for, its station or -1.
template <typename Id>
auto server_list_sink(const char* server, std::vector<int> slots, Id make_id)
{
    return [server, slots = std::move(slots), make_id](int i, std::string name, std::vector<fm::YtTrack> t, std::string key) {
        const int slot = i >= 0 && i < (int)slots.size() ? slots[i] : -1;
        if (slot < 0 && t.empty()) return;
        std::lock_guard<std::mutex> lk(g_server_lists_mu);
        g_server_lists.push_back({server, slot, std::move(name), key.empty() ? std::string() : make_id(key), std::move(t)});
    };
}

void take_server_lists()
{
    std::vector<ServerList> done;
    {
        std::lock_guard<std::mutex> lk(g_server_lists_mu);
        done.swap(g_server_lists);
    }
    for (auto& a : done) {
        if(a.slot<0 && !a.id.empty()){
            // A server playlist that is already a source (from the server's remembered lists, now read again).
            const int n=std::min<int>((int)g_engine.station_count(),(int)source_ids.size());
            for(int j=0;j<n;++j)
                if(source_ids[j]==a.id){ a.slot=j; break; }
        }
        if(a.slot>=0){
            // A Plex / Subsonic source that is a station of its own: its songs go to the station (Custom keeps a copy
            // only while it has no songs of its own in music\ and so keeps its other sources).
            if(const auto x=g_server_x.find(a.slot);x!=g_server_x.end() && x->second.first<fm::kMaxExtraStations && g_xeng[x->second.first]){
                const int xi=x->second.first, xk=x->second.second;
                const size_t n=a.tracks.size();
                if(g_has_local) g_xeng[xi]->set_tracks(xk,std::move(a.tracks));
                else g_xeng[xi]->set_tracks(xk,a.tracks);
                static bool told[fm::kMaxExtraStations]={};
                if(!told[xi]){ told[xi]=true; logf("%s: '%s' plays on your station %s (%zu songs)",a.server,a.name.c_str(),g_extras[xi].name.c_str(),n); }
                if(g_has_local){ if(!a.id.empty())source_arrived(a.slot,a.id); continue; }
            }
            g_engine.set_tracks(a.slot,std::move(a.tracks));
            if(!a.id.empty())source_arrived(a.slot,a.id);
            continue;
        }
        fm::Station s;
        s.name = widen(a.name.empty() ? std::string("Playlist") : a.name);
        s.url = std::string(a.server) + ":" + a.name;
        s.youtube = true;
        const int i = can_add_nonlocal_source() ? g_engine.add_station(s) : -1;
        if (i < 0) {
            if (!g_server_full_told) logf("%s: Custom has as many music sources as it can take; '%s' and later ones left out", a.server, a.name.c_str());
            g_server_full_told = true;
            continue;
        }
        const size_t n = a.tracks.size();
        g_engine.set_tracks(i, std::move(a.tracks));
        source_arrived(i,a.id);
        logf("%s: '%s' is now a source on Custom (%zu songs)", a.server, a.name.c_str(), n);
    }
}

// The station playing in a group of yours: its place in g_extras[x].members, or -1 (not a group, or nothing to play).
int group_member(int x)
{
    if (x < 0 || x >= (int)g_extras.size() || !g_xeng[x]) return -1;
    const auto& members = g_extras[x].members;
    const int source = g_xeng[x]->station_index();
    for (int k = 0; k < (int)members.size(); ++k) if (members[k].source == source) return k;
    return -1;
}

// A group of yours tuned in your car: its next (or previous) source.
void switch_group_source(bool next)
{
    if (g_cur_x < 0 || !g_xeng[g_cur_x]) return;
    fm::RadioEngine& e = *g_xeng[g_cur_x];
    if (next) e.next_station(); else e.prev_station();
    resume_after_pause("switched source");
    const int i = e.station_index();
    logf("custom-radio: %s: source %d/%d: %s", g_extras[g_cur_x].name.c_str(), e.visible_pos(i) + 1, e.visible_count(),
         narrow(e.station_name(i)).c_str());
    e.request_media();
    g_source_ms = GetTickCount64();
    if (g_cfg.now_playing) g_np.source_switched(g_cur_x, e.now_playing_seq(), g_source_ms);   // the card: its song
}

void announce()
{
    const int i = g_engine.station_index();
    logf("custom-radio: station %d/%d: %s (volume %d)", g_engine.visible_pos(i) + 1, g_engine.visible_count(),
         narrow(g_engine.station_name(i)).c_str(), g_engine.volume());
}

int g_game_w = 0, g_game_h = 0;   // the game's output size (0 = unknown)

#include "menu_spotify_live.inc"
// The volume a station of yours, or a station in a group, plays at: its own, else its group's, else Custom's.
static int station_volume(int x)
{
    return g_xeng[x] ? g_xeng[x]->volume() : g_extras[x].volume < 0 ? g_cfg.volume : g_extras[x].volume;
}
static int member_volume(int x, int m)
{
    const ExtraStation& g = g_extras[x];
    const int v = g.members[m].volume < 0 ? g.volume : g.members[m].volume;
    return v < 0 ? g_cfg.volume : v;
}
// The menu's Stations tab: the stations of your own (as found when the game started). Custom is not one of them.
static std::vector<fm::menu::StationRow> menu_stations()
{
    std::vector<fm::menu::StationRow> out;
    for (size_t i = 0; i < g_extras.size(); ++i) {
        const ExtraStation& s = g_extras[i];
        std::string what, tag;   // tag: what plays, when the name doesn't say it
        if (!s.members.empty()) {
            const std::string count = std::to_string(s.members.size()) + (s.members.size() == 1 ? " station" : " stations");
            what = "A group of " + count + ":";
            for (const auto& m : s.members) {
                const size_t c = m.dir.find_last_of(L"\\/");
                what += "\n- " + m.name + " (stations\\" + narrow(c == std::wstring::npos ? m.dir : m.dir.substr(c + 1)) + ")";
            }
            what += "\n\nWhile it plays, the source button switches between them. To add a station or take one out, set "
                    "Group on that station's page.\n\nFolder: stations\\" + narrow(folder_name(s.dir));
            what += "\n\nPlace on the radio wheel: " + std::to_string(i + 1) + (i ? "" : " (right after Custom)");
            what += s.logo.empty() ? "\nLogo: Custom's (put a logo.png in the group's folder)"
                  : s.logo.rfind(s.dir + L"\\logo.", 0) == 0 ? "\nLogo: the group's own"
                  : "\nLogo: its first station's (put a logo.png in the group's folder for one of its own)";
            out.push_back({what, s.name, 1});
            for (const auto& m : s.members)   // same order as station_refs
                out.push_back({"In the group " + s.name + ": while the group plays, the source button switches to it.\n\nIts place on the "
                               "wheel and its world radios are the group's.\n\nFolder: stations\\" + narrow(folder_name(s.dir)) + "\\" + narrow(folder_name(m.dir)),
                               m.name, 4,
                               m.source < 0 ? -1 : member_volume(int(i), int(&m - s.members.data()))});
            continue;
        }
        if (s.src.media == 1) { what = "Plays Spotify."; tag = "Spotify"; }
        else if (s.src.media == 2) { what = "Plays Apple Music."; tag = "Apple Music"; }
        else if (s.src.media == 3) { what = "Plays TIDAL."; tag = "TIDAL"; }
        else if (s.src.media == 4) { what = "Plays the Media app: whatever app or browser tab Windows lists as playing."; tag = "Media app"; }
        else if (s.src.url.rfind("plex:", 0) == 0) { what = "Plays from Plex: " + s.src.url.substr(5); tag = "Plex"; }
        else if (s.src.url.rfind("subsonic:", 0) == 0) {
            what = "Plays from Subsonic: " + (s.src.url.rfind("subsonic:name:", 0) == 0 ? s.src.url.substr(14) : s.name);
            tag = "Subsonic";
        }
        else if (s.src.youtube) { what = "Plays a YouTube link:\n" + s.src.url; tag = "YouTube"; }
        else if (!s.src.url.empty()) { what = "Plays an internet radio stream:\n" + s.src.url; tag = "Internet radio"; }
        else if (g_xeng[i]) what = "Plays the songs in its folder.";
        else { what = "No songs in its folder yet: plays Custom's music. Add songs and restart the game."; tag = "no songs yet"; }
        const size_t cut = s.dir.find_last_of(L"\\/");
        const std::wstring folder = cut == std::wstring::npos ? s.dir : s.dir.substr(cut + 1);
        what += "\n\nFolder: stations\\" + narrow(folder) + (s.rename_to.empty() ? std::string() : " (becomes " + s.rename_to + " at the next start)") +
                "\nNumber: " + std::to_string(s.id) + "\nPlace on the radio wheel: " + std::to_string(i + 1) + (i ? "" : " (right after Custom)");
        what += s.logo.empty() ? "\nLogo: Custom's (put a logo.png in its folder)" : "\nLogo: its own";
        if (s.is_auto) what += "\nMade for you from a source you turned on.";
        out.push_back({what, s.name + (tag.empty() || same_name(tag, s.name) ? std::string() : " (" + tag + ")"), 1, g_xeng[i] ? station_volume(int(i)) : -1});
    }
    for (const auto& [name, dir] : g_hidden) {
        const size_t cut = dir.find_last_of(L"\\/");
        out.push_back({"Hidden: not on the radio wheel or in the world. Its folder, music and settings are kept.\n\nTo bring it back, select it, "
                         "turn on Show on the radio wheel and restart the game.\n\nFolder: stations\\" +
                         narrow(cut == std::wstring::npos ? dir : dir.substr(cut + 1)),
                         name + " (hidden)", 2});
    }
    for (const auto& [name, dir] : g_left_out) {
        const size_t cut = dir.find_last_of(L"\\/");
        out.push_back({"Not on the wheel or in the world: the game's radio wheel has room for " + std::to_string(fm::wheel_station_room()) +
                         " stations of your own, and this one comes after those (by position, then number).\n\nHide another station, "
                         "give this one a lower position, or move out another station's "
                         "folder, then restart the game.\n\nFolder: stations\\" +
                         narrow(cut == std::wstring::npos ? dir : dir.substr(cut + 1)),
                         name + " (no room)", 3});
    }
    if (g_started_separate && g_extras.empty())
        out.push_back({"In Sources, turn on Spotify, Apple Music or TIDAL or add a YouTube link, or make a folder in the stations folder, "
                         "then restart the game.", "No stations of your own yet", 0});
    return out;
}
// What each line of the Stations page is, in menu_stations' order. kind: 0 = a line that is no station, 1 = on
// the wheel (x = its g_extras index), 2 = hidden, 3 = no room, 4 = a station in group x.
struct StationRef { int kind = 0; int x = -1; std::string name; std::wstring dir; int member = -1; };
static StationRef station_on_wheel(int x) { return {1, x, g_extras[x].name, g_extras[x].dir}; }
static StationRef station_in_group(int x, int m) { const auto& s = g_extras[x].members[m]; return {4, x, s.name, s.dir, m}; }
static std::vector<StationRef> station_refs()
{
    std::vector<StationRef> out;
    for (int i = 0; i < (int)g_extras.size(); ++i) {
        out.push_back(station_on_wheel(i));
        for (int m = 0; m < (int)g_extras[i].members.size(); ++m) out.push_back(station_in_group(i, m));
    }
    for (const auto& [name, dir] : g_hidden) out.push_back({2, -1, name, dir});
    for (const auto& [name, dir] : g_left_out) out.push_back({3, -1, name, dir});
    return out;
}
static StationRef station_ref(int ix)
{
    const auto all = station_refs();
    return ix >= 0 && ix < (int)all.size() ? all[ix] : StationRef{};
}
static std::string group_display(const std::wstring& folder);   // a group folder's name (below)
// The Stations page as a whole: the places used, and the saved changes that wait for a restart.
// The Stations tab's "Double-tap Right goes to" choices: your stations on the wheel now, as {hash (hex), name}.
static std::vector<std::pair<std::string, std::string>> menu_tap_targets()
{
    std::vector<std::pair<std::string, std::string>> out;
    char id[16];
    auto add = [&](uint32_t h) {
        if (!on_wheel_now(h)) return;
        snprintf(id, sizeof id, "%08X", h);
        out.push_back({id, station_label(h)});
    };
    add(fm::kCustomHash);
    for (const auto& x : g_extras) add(x.hash);
    return out;
}

static std::map<std::string, std::string> menu_stations_info()
{
    std::map<std::string, std::string> m;
    const bool separate = g_cfg.wheel_mode && g_cfg.game_sound && g_cfg.separate_stations;
    int pending = 0;
    std::string changes;
    auto add = [&](const std::string& text) { ++pending; changes += "\n- " + text; };
    if (separate != g_started_separate) add(separate ? "Multiple stations turns on" : "Multiple stations turns off");
    if (separate && g_started_separate)
        for (const StationRef& r : station_refs()) {
            const auto was = g_start_wheel.find(r.dir);
            if (r.kind == 1 || r.kind == 4) {   // a move into or out of a group, asked for on its page
                wchar_t to[256] = {};
                GetPrivateProfileStringW(L"station", L"move_to_group", L"", to, 256, (r.dir + L"\\station.ini").c_str());
                if (*to) add(r.name + (std::wstring(to) == L"-" ? std::string(" leaves its group") : " moves to the group " + group_display(to)));
            }
            if (r.kind == 0 || r.kind == 4 || was == g_start_wheel.end()) continue;
            const std::wstring ini = ini_of(r.dir);
            const bool on = GetPrivateProfileIntW(L"station", L"on_wheel", 1, ini.c_str()) != 0;
            const int pos = std::clamp((int)GetPrivateProfileIntW(L"station", L"position", 0, ini.c_str()), 0, 999);
            if (on != was->second.first) add(r.name + (on ? " comes back on the wheel" : " leaves the wheel"));
            else if (on && pos != was->second.second) add(r.name + (pos ? " moves to position " + std::to_string(pos) : std::string(" gets an automatic position")));
        }
    m["started"] = g_started_separate ? "1" : "0";
    m["used"] = std::to_string(g_extras.size());
    m["room"] = std::to_string(std::clamp(g_cfg.station_limit, 0, fm::wheel_station_room()));
    m["pending"] = std::to_string(pending);
    m["changes"] = changes;
    return m;
}
static std::string menu_station_open(int ix)
{
    const StationRef r = station_ref(ix);
    if (r.kind == 0) return "This station is gone. Reopen the list.";
    const auto result = ShellExecuteW(nullptr, L"open", r.dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return (INT_PTR)result > 32 ? "Opened the station's folder." : "Could not open the station's folder.";
}
// The wheel settings every station of yours has (also hidden ones and those with no room), read from its station.ini.
static void station_wheel_settings(const StationRef& r, std::map<std::string, std::string>& m)
{
    const std::wstring ini = ini_of(r.dir);
    m["kind"] = std::to_string(r.kind);
    m["on_wheel"] = GetPrivateProfileIntW(L"station", L"on_wheel", 1, ini.c_str()) ? "1" : "0";
    m["position"] = std::to_string(std::clamp((int)GetPrivateProfileIntW(L"station", L"position", 0, ini.c_str()), 0, 999));
    m["positions"] = std::to_string(g_extras.size() + g_hidden.size() + g_left_out.size());
    m["place"] = r.kind == 1 ? std::to_string(r.x + 1) : "0";
    const bool is_group = r.kind == 1 && !g_extras[r.x].members.empty();
    m["is_group"] = is_group ? "1" : "0";
    // Its place in the world: its own genre ("" = Custom's) and chance (-1 = shared), and the general genre.
    {
        wchar_t g[128] = {};
        GetPrivateProfileStringW(L"station", L"world_genre", L"", g, 128, ini.c_str());
        m["world_genre"] = trim(narrow(g));
        m["world_share"] = std::to_string(std::clamp((int)GetPrivateProfileIntW(L"station", L"world_share", -1, ini.c_str()), -1, 100));
        m["general_genre"] = g_cfg.world_genre;
    }
}
// The group folders in stations\ (folder name, the group's name), sorted by name.
static std::string group_display(const std::wstring& folder)
{
    wchar_t buf[256] = {};
    GetPrivateProfileStringW(L"station", L"name", folder.c_str(), buf, 256, (g_dir + L"\\stations\\" + folder + L"\\group.ini").c_str());
    const std::string name = trim(narrow(buf));
    return name.empty() ? narrow(folder) : name;
}
static std::vector<std::pair<std::string, std::string>> menu_groups()
{
    std::vector<std::pair<std::string, std::string>> out;
    const std::wstring root = g_dir + L"\\stations";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((root + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        const std::wstring n = fd.cFileName;
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || n == L"." || n == L"..") continue;
        if (GetFileAttributesW((root + L"\\" + n + L"\\group.ini").c_str()) != INVALID_FILE_ATTRIBUTES) out.push_back({narrow(n), group_display(n)});
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return _stricmp(a.second.c_str(), b.second.c_str()) < 0; });
    return out;
}
// A new group from the menu: its folder (named as the group) with a group.ini in it. It is on the wheel from the next
// start, once a station is in it.
static std::string menu_group_new(const std::string& typed)
{
    const std::string name = trim(typed);
    std::string problem = station_name_problem(name);
    if (!problem.empty()) {
        static const std::pair<std::string, std::string> words[] = {
            {"Enter a station name.", "Enter a group name."}, {"Station names", "Group names"}, {"A station name", "A group name"}};
        for (const auto& [from, to] : words)
            if (const size_t at = problem.find(from); at != std::string::npos) problem.replace(at, from.size(), to);
        return problem;
    }
    const std::wstring root = g_dir + L"\\stations", dir = root + L"\\" + widen(name);
    CreateDirectoryW(root.c_str(), nullptr);
    if (GetFileAttributesW(dir.c_str()) != INVALID_FILE_ATTRIBUTES)
        return "There is already a folder called " + name + " in the stations folder. Choose another name.";
    if (!CreateDirectoryW(dir.c_str(), nullptr)) return "Could not make the group's folder.";
    if (!WritePrivateProfileStringW(L"station", L"name", widen(name).c_str(), (dir + L"\\group.ini").c_str())) {
        RemoveDirectoryW(dir.c_str());
        return "Could not make the group's group.ini.";
    }
    logf("stations: new group \"%s\" made from the menu (folder stations\\%s)", name.c_str(), name.c_str());
    return "Made the group " + name + ". Now set Group on its stations' pages and restart the game.";
}
// Where a station's folder goes at the next start: into the group folder `to`, or out of its group ("").
static std::string station_group_set(const StationRef& r, const std::string& to)
{
    const std::string at = r.kind == 4 ? narrow(folder_name(g_extras[r.x].dir)) : std::string();
    if (!to.empty() && GetFileAttributesW((g_dir + L"\\stations\\" + widen(to) + L"\\group.ini").c_str()) == INVALID_FILE_ATTRIBUTES)
        return "That group's folder is gone. Reopen the menu.";
    const bool same = _stricmp(to.c_str(), at.c_str()) == 0;
    const std::wstring value = to.empty() ? std::wstring(L"-") : widen(to);
    if (!WritePrivateProfileStringW(L"station", L"move_to_group", same ? nullptr : value.c_str(), (r.dir + L"\\station.ini").c_str()))
        return "Could not save.";
    if (same) {
        logf("stations: %s stays %s", r.name.c_str(), at.empty() ? "on its own" : ("in the group " + at).c_str());
        return "No change: it stays where it is.";
    }
    const std::string where = to.empty() ? "leaves the group " + group_display(widen(at)) : "moves to the group " + group_display(widen(to));
    logf("stations: %s %s at the next start", r.name.c_str(), where.c_str());
    return r.name + " " + where + " the next time the game starts.";
}
// D2: a station of your own's settings for the Stations page (ix = its line there).
static std::map<std::string, std::string> menu_station_get(int ix)
{
    std::map<std::string, std::string> m;
    const StationRef r = station_ref(ix);
    if (r.kind == 0) return m;
    if (r.kind == 4) {   // in a group: its own name and sound; its place on the wheel and in the world are the group's
        const ExtraStation& g = g_extras[r.x];
        const ExtraStation::Member& s = g.members[r.member];
        const int shuffle = s.shuffle < 0 ? g.shuffle : s.shuffle;
        m["kind"] = "4";
        m["name"] = s.name;
        m["group"] = g.name;
        m["folder"] = narrow(folder_name(s.dir));
        m["has_engine"] = s.source >= 0 ? "1" : "0";
        m["local"] = s.source >= 0 && !s.streaming ? "1" : "0";
        m["shuffle"] = (shuffle < 0 ? g_cfg.shuffle : shuffle != 0) ? "1" : "0";
        m["volume"] = std::to_string(member_volume(r.x, r.member));
        m["group_at"] = narrow(folder_name(g.dir));
        wchar_t to[256] = {};
        GetPrivateProfileStringW(L"station", L"move_to_group", L"", to, 256, (s.dir + L"\\station.ini").c_str());
        m["group_to"] = narrow(to);
        return m;
    }
    station_wheel_settings(r, m);
    if (r.kind != 1) { m["name"] = r.name; return m; }
    if (g_extras[r.x].members.empty()) {   // on its own: the group it goes into at the next start, if any
        wchar_t to[256] = {};
        GetPrivateProfileStringW(L"station", L"move_to_group", L"", to, 256, (r.dir + L"\\station.ini").c_str());
        m["group_to"] = narrow(to);
    }
    const int i = r.x;
    const ExtraStation& s = g_extras[i];
    const size_t cut = s.dir.find_last_of(L"\\/");
    m["name"] = s.name;
    m["folder"] = narrow(cut == std::wstring::npos ? s.dir : s.dir.substr(cut + 1));
    m["local"] = g_xeng[i] && !s.streaming ? "1" : "0";
    m["has_engine"] = g_xeng[i] ? "1" : "0";
    m["shuffle"] = (s.shuffle < 0 ? g_cfg.shuffle : s.shuffle != 0) ? "1" : "0";
    m["volume"] = std::to_string(station_volume(i));
    return m;
}
// A station in a group: its name, shuffle and volume, kept in its own station.ini.
static std::string member_set(const StationRef& r, const std::string& key, const std::string& value)
{
    ExtraStation& g = g_extras[r.x];
    ExtraStation::Member& s = g.members[r.member];
    fm::RadioEngine* e = s.source >= 0 ? g_xeng[r.x].get() : nullptr;
    const std::wstring ini = s.dir + L"\\station.ini";
    if (key == "name") {
        const std::string name = trim(value);
        if (name.empty()) return "Enter a station name.";
        if (name == s.name) return "No changes.";
        if (const std::string problem = station_name_problem(name); !problem.empty()) return problem;
        for (const auto& other : g.members)
            if (&other != &s && same_name(name, other.name)) return "Another station in this group is already called " + other.name + ". Choose another name.";
        if (!WritePrivateProfileStringW(L"station", L"name", widen(name).c_str(), ini.c_str())) return "Could not save the name.";
        logf("stations: \"%s\" in %s renamed \"%s\"", s.name.c_str(), g.name.c_str(), name.c_str());
        s.name = name;
        return "Saved.";
    }
    if (key == "shuffle") {
        s.shuffle = value == "1";
        if (!WritePrivateProfileStringW(L"station", L"shuffle", s.shuffle ? L"1" : L"0", ini.c_str())) return "Could not save.";
        if (e) e->set_source_shuffle(s.source, s.shuffle);
        logf("stations: %s in %s: shuffle %s", s.name.c_str(), g.name.c_str(), s.shuffle ? "on" : "off");
        return s.shuffle ? "Shuffle on. Starts with the next song." : "Shuffle off. Starts with the next song.";
    }
    if (key == "volume") {
        s.volume = std::clamp(atoi(value.c_str()), 0, 100);
        if (e) e->set_source_volume(s.source, s.volume);
        if (!WritePrivateProfileStringW(L"station", L"volume", std::to_wstring(s.volume).c_str(), ini.c_str())) return "Could not save.";
        logf("stations: %s in %s: volume %d", s.name.c_str(), g.name.c_str(), s.volume);
        return "";
    }
    return "Change this on the group's page.";
}
static std::string station_set(const StationRef& r, const std::string& key, const std::string& value)
{
    if (r.kind == 0) return "This station is gone. Reopen the list.";
    if (key == "group" && (r.kind == 4 || (r.kind == 1 && g_extras[r.x].members.empty()))) return station_group_set(r, value);
    if (r.kind == 4) return member_set(r, key, value);
    if (key == "world_genre" || key == "world_share") {   // its place in the world: saved, and used at once
        const std::wstring ini = ini_of(r.dir);
        if (key == "world_genre") {
            if (!WritePrivateProfileStringW(L"station", L"world_genre", value.empty() ? nullptr : widen(value).c_str(), ini.c_str())) return "Could not save.";
            if (r.kind == 1) g_extras[r.x].world_genre = value;
        } else {
            const int v = std::clamp(atoi(value.c_str()), -1, 100);
            if (!WritePrivateProfileStringW(L"station", L"world_share", v < 0 ? nullptr : std::to_wstring(v).c_str(), ini.c_str())) return "Could not save.";
            if (r.kind == 1) g_extras[r.x].world_share = v;
        }
        if (r.kind == 1) g_world_dirty = true;   // applied on the next script tick
        logf("stations: %s: %s = %s", r.name.c_str(), key.c_str(), value.empty() ? "(Custom's)" : value.c_str());
        return r.kind == 1 ? "" : "Saved. Used when the station is on the radio wheel.";
    }
    if (key == "on_wheel" || key == "position") {   // wheel settings: saved now, used at the next game start
        const std::wstring ini = ini_of(r.dir);
        if (key == "on_wheel") {
            const bool on = value == "1";
            if (!WritePrivateProfileStringW(L"station", L"on_wheel", on ? nullptr : L"0", ini.c_str())) return "Could not save.";
            logf("stations: %s: %s the wheel from the next game start", r.name.c_str(), on ? "back on" : "off");
            const bool now_on = r.kind != 2;
            if (on == now_on) return on ? "On the radio wheel." : "Off the radio wheel.";
            return on ? "Saved. The station comes back on the radio wheel the next time the game starts."
                      : "Saved. The station leaves the radio wheel the next time the game starts. Its folder, music and settings are kept.";
        }
        const int p = std::clamp(atoi(value.c_str()), 0, 999);
        if (!WritePrivateProfileStringW(L"station", L"position", p ? std::to_wstring(p).c_str() : nullptr, ini.c_str())) return "Could not save.";
        logf("stations: %s: position %d from the next game start", r.name.c_str(), p);
        return p ? "Saved. The new order shows the next time the game starts." : "Saved: automatic place. Shows the next time the game starts.";
    }
    if (r.kind != 1) return "This station is not on the radio wheel now.";
    const int i = r.x;
    ExtraStation& s = g_extras[i];
    const std::wstring ini = ini_of(s.dir);
    if (key == "name") {
        const size_t a = value.find_first_not_of(" \t"), b = value.find_last_not_of(" \t");
        const std::string name = a == std::string::npos ? std::string() : value.substr(a, b - a + 1);
        if (name.empty()) return "Enter a station name.";
        if (name == s.name) return "No changes.";
        if (const std::string problem = station_name_problem(name); !problem.empty()) return problem;
        // Not taken: by Custom, another station (on the wheel or not), or another folder in stations\.
        const std::wstring own = folder_name(s.dir);
        if (same_name(name, g_cfg.station_name.empty() ? "Custom" : g_cfg.station_name))
            return "Custom is already called " + name + ". Choose another name.";
        for (size_t k = 0; k < g_extras.size(); ++k)
            if ((int)k != i && same_name(name, g_extras[k].name)) return "Another station is already called " + g_extras[k].name + ". Choose another name.";
        for (const auto& lo : g_left_out)
            if (same_name(name, lo.first)) return "Another station is already called " + lo.first + ". Choose another name.";
        for (const auto& hd : g_hidden)
            if (same_name(name, hd.first)) return "Another station is already called " + hd.first + ". Choose another name.";
        if (s.is_group) {   // a group: its name in group.ini (its folder keeps its name)
            if (!WritePrivateProfileStringW(L"station", L"name", widen(name).c_str(), ini.c_str())) return "Could not save the name.";
            logf("stations: group \"%s\" renamed \"%s\"", s.name.c_str(), name.c_str());
            s.name = name;
            fm::text_hook_rename_station(s.hash, name);
            return "Saved. Reopen the radio wheel to see the new name.";
        }
        {
            const std::wstring root = s.dir.substr(0, s.dir.size() - own.size() - 1);
            WIN32_FIND_DATAW fd;
            HANDLE fh = FindFirstFileW((root + L"\\*").c_str(), &fd);
            bool taken = false;
            if (fh != INVALID_HANDLE_VALUE) {
                do {
                    const std::wstring n = fd.cFileName;
                    if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && n != L"." && n != L".." && _wcsicmp(n.c_str(), own.c_str()) != 0 &&
                        _wcsicmp(n.c_str(), widen(name).c_str()) == 0) taken = true;
                } while (!taken && FindNextFileW(fh, &fd));
                FindClose(fh);
            }
            if (taken) return "Another folder in stations is already called " + name + ". Choose another name.";
        }
        if (!WritePrivateProfileStringW(L"station", L"name", widen(name).c_str(), ini.c_str())) return "Could not save the name.";
        const bool move = widen(name) != own;
        WritePrivateProfileStringW(L"station", L"rename_folder", move ? L"1" : nullptr, ini.c_str());
        s.rename_to = move ? name : std::string();
        logf("stations: \"%s\" renamed \"%s\"", s.name.c_str(), name.c_str());
        s.name = name;
        fm::text_hook_rename_station(s.hash, name);
        return move ? "Saved. Reopen the radio wheel to see the new name. The folder gets the new name the next time the game starts."
                    : "Saved. Reopen the radio wheel to see the new name.";
    }
    if (key == "shuffle") {
        s.shuffle = value == "1";
        if (!WritePrivateProfileStringW(L"station", L"shuffle", s.shuffle ? L"1" : L"0", ini.c_str())) return "Could not save.";
        if (g_xeng[i]) g_xeng[i]->set_shuffle(s.shuffle != 0);
        logf("stations: %s: shuffle %s", s.name.c_str(), s.shuffle ? "on" : "off");
        return s.shuffle ? "Shuffle on. Starts with the next song." : "Shuffle off. Starts with the next song.";
    }
    if (key == "volume") {
        const int v = std::clamp(atoi(value.c_str()), 0, 100);
        s.volume = v;
        if (g_xeng[i]) g_xeng[i]->change_volume(v - g_xeng[i]->volume());
        if (!WritePrivateProfileStringW(L"station", L"volume", std::to_wstring(v).c_str(), ini.c_str())) return "Could not save.";
        return "";
    }
    return "Unknown setting.";
}
static std::string menu_station_set(int ix, const std::string& key, const std::string& value) { return station_set(station_ref(ix), key, value); }
#include "soloist_native.inc"
#include "menu_integration.inc"

// The Custom Radio Settings page is served on the script tick. VISE 0.6 runs script ticks only while the
// game's gameplay scripts run, so none come while the pause menu is open: changes queued up unseen and
// were thrown away as stale when the game resumed (issues #70 and #64). When ticks have stopped, the
// overlay's frame (still drawn while paused) serves the page instead.
std::atomic<unsigned long long> g_last_tick_ms{0};
std::recursive_mutex g_pause_menu_mu;
bool service_pause_menu(bool paused, bool focused)
{
    std::lock_guard<std::recursive_mutex> lk(g_pause_menu_mu);
    const bool native = fm::pause_row::service(native_panel, g_menu.act, paused, focused);
    native_editor.tick(native && focused && fm::pause_row::active());
    return native;
}
void pause_menu_frame()
{
    if (!g_engine_started) return;
    const unsigned long long last = g_last_tick_ms.load();
    if (!last || GetTickCount64() - last < 150) return;   // the script tick is running: it serves the page
    std::unique_lock<std::recursive_mutex> lk(g_pause_menu_mu, std::try_to_lock);
    if (!lk.owns_lock()) return;
    static bool said = false;
    if (!said) {
        said = true;
        logf("native radio: no script ticks while paused (VISE 0.6); the settings page runs from the overlay's frames");
    }
    // The controller is read on the script tick too: without this its last state (often the button that
    // paused the game) stays held, and the name editor waits for it to be let go forever.
    poll_pad();
    service_pause_menu(true, game_focused());
}

// remember_position: keep the song and place in state.ini (#94).
void remember_position(bool now)
{
    if (!g_cfg.remember_position || !g_engine_started) return;
    int st = -1;
    std::wstring song;
    double pos = 0;
    if (!g_engine.now_song(st, song, pos) || st < 0 || (size_t)st >= source_ids.size() || source_ids[st].empty()) return;
    const std::string id = source_ids[st], key = narrow(song);
    if (!now && id == g_resume_source && key == g_resume_song && std::fabs(pos - g_resume_pos) < 5.0) return;
    g_resume_source = id;
    g_resume_song = key;
    g_resume_pos = pos;
    save_state();
}

std::wstring g_logo_file;          // Custom's logo picture (empty: the bundled CUSTOM artwork)
std::vector<std::wstring> g_station_logo_files;   // the stations of your own: their logo files ([0]: Custom, unused)
bool g_logo_hook = false;          // the plugin's own DirectStorage logo hook is running

// The plugin's own logo hook, for VISE versions that can't show pictures on the wheel.
void start_logo_hook()
{
    if (g_logo_hook) return;
    g_logo_hook = true;
    fm::custom_logo_start(&logf, g_logo_file);
}

// ---- ad and news breaks (#106) ----
// After a song, now and then, a real break from the game: one of its adverts or a news bulletin, on the station in your
// car (Custom or one of your own: every source, Spotify and YouTube too). A station's own table has only its show (the
// native station, PR #128), so it never gets one by itself. With the song at its end, the station's player holds
// (Spotify pauses), the station gets the break table (its show plus The Vault's adverts, news and DJ lines,
// real_station.cpp), songs-only is lifted and its schedule is run through quickly, with the car's radio silent, until
// an item of break length comes up. The game plays that item itself (it isn't the station's song). The station gets
// its own table back at once, so what follows is your music again.
// The search is MathGus's news finder from PR #80, which found the way and the list of known adverts.
constexpr uint32_t kKnownItems[] = {   // sorted: adverts and talk of 40 to 120 s (PR #80)
#include "known_items.inc"
};
enum class BreakState { idle, searching, on_air, back };
BreakState g_break = BreakState::idle;
bool g_ad_hold = false;          // the break's station's player waits for the break
int g_break_station = -1;        // that station: 0 = Custom, n = your station n (its buffer)
double g_break_quiet = 0.0;      // the car's radio stays silent this long (what the search passes by)

bool ad_break_tick(const vise::game::NativeInvoker& inv, double dt)
{
    constexpr float kItemMin = 40.f, kItemMax = 120.f, kSongMin = 100.f, kSkipMax = 7200.f;
    static uint32_t s_item = 0, s_last = 0;
    static double s_time = 0.0, s_wait = 0.0, s_heard = 0.0, s_unheard = 0.0;
    static int s_skips = 0;
    static unsigned s_rolled = 0, s_song_at_hold = 0;
    static const fm::RadioEngine* s_rolled_eng = nullptr;
    static fm::RadioEngine* s_eng = &g_engine;   // the break's station: its player, its name in the game
    static uint32_t s_hash = fm::kCustomHash;
    // The station in your car: 0 = Custom, n = your station n (-1: none).
    const auto tuned = [] { return our_live() ? (g_cur_x >= 0 ? g_cur_x + 1 : 0) : -1; };
    const auto on_air_here = [&] { return g_break_station >= 0 && tuned() == g_break_station; };
    const auto songs_only = [&](bool on) { inv.call<void>(N::AUDIO::_SET_RADIO_STATION_MUSIC_ONLY, s_hash, on); };
    const auto item = [&] { return inv.call<uint32_t>(N::AUDIO::GET_CURRENT_TRACK_SOUND_NAME, s_hash); };
    const auto length = [&] { return inv.call<float>(N::AUDIO::_GET_CURRENT_TRACK_DURATION, s_hash); };
    const auto skip = [&] {
        const float left = inv.call<float>(N::AUDIO::_GET_CURRENT_TRACK_TIME_REMAINING, s_hash);
        if (left > 0.f && left < kSkipMax) inv.call<bool>(N::AUDIO::_SKIP_RADIO_STATION_FORWARD, s_hash, left + 0.2f);
        s_wait = 0.12;
        s_heard = s_unheard = 0.0;
        ++s_skips;
    };
    // The player goes on with the next song.
    const auto release = [&] {
        if (!g_ad_hold) return;
        g_ad_hold = false;
        if (s_eng->now_playing_seq() == s_song_at_hold) s_eng->next_track();
    };
    // The station's own table back: from here on the game picks your music again.
    const auto own_table = [&] {
        songs_only(true);
        fm::real_station_break_end();
    };
    s_time += dt;
    s_wait -= dt;
    if (g_break == BreakState::searching) g_break_quiet = 0.2;
    else if (g_break_quiet > 0.0) g_break_quiet -= dt;
    switch (g_break) {
    case BreakState::idle: {
        const int chance = std::clamp(g_cfg.ad_breaks, 0, 100);
        const int t = tuned();
        if (!chance || !g_game_sound || t < 0 || g_user_paused || g_game_paused) return false;
        fm::RadioEngine& e = cur_engine();
        const fm::NowPlaying np = e.now_playing();
        const unsigned seq = e.now_playing_seq();
        if (np.len_s < 20.0 || np.pos_s <= 0.0 || np.len_s - np.pos_s > 1.0 || (seq == s_rolled && &e == s_rolled_eng))
            return false;
        s_rolled = seq;   // one roll per song
        s_rolled_eng = &e;
        static std::mt19937 s_rng{(unsigned)GetTickCount64()};
        if ((int)(s_rng() % 100) >= chance) return false;
        s_eng = &e;
        s_hash = t == 0 ? fm::kCustomHash : g_extras[t - 1].hash;
        if (!fm::real_station_break_begin(t)) {
            logf("break: skipped (the native station isn't ready for one)");
            return false;
        }
        g_break_station = t;
        g_ad_hold = true;
        s_song_at_hold = seq;
        s_time = s_wait = 0.0;
        s_skips = 0;
        s_last = item();
        logf("break: after \"%s\" on %s: looking for an advert or the news", np.text.c_str(),
             t == 0 ? "Custom" : g_extras[t - 1].name.c_str());
        songs_only(false);
        g_break = BreakState::searching;
        return true;
    }
    case BreakState::searching: {
        if (!on_air_here()) {
            logf("break: dropped (the station isn't on in your car)");
            own_table();
            release();
            g_break = BreakState::idle;
            g_break_station = -1;
            return true;
        }
        const uint32_t h = item();
        if (h && h != s_last) {
            s_last = h;
            s_wait = 0.0;
            const float len = length();
            if (len >= kItemMin && len <= kItemMax) {
                const bool known = std::binary_search(std::begin(kKnownItems), std::end(kKnownItems), h);
                logf("break: %s %08x, %.0f s, after %d items and %.1f s", known ? "an advert" : "the news", h, len, s_skips, s_time);
                s_item = h;
                s_time = 0.0;
                own_table();   // it plays on; what follows it comes from the station's own table: your music
                g_break = BreakState::on_air;
                return true;
            }
        }
        if (s_time > 2.0) {
            logf("break: none came up (%d items passed, %.1f s); on with the songs", s_skips, s_time);
            own_table();
            release();
            s_time = 0.0;
            g_break = BreakState::back;
        } else if (s_wait <= 0.0) skip();
        return true;
    }
    case BreakState::on_air: {
        const uint32_t h = item();
        if (!on_air_here()) {
            logf("break: you left the station");
        } else if (h && h != s_item) {
            logf("break: over after %.0f s", s_time);
        } else return true;
        release();
        s_time = 0.0;
        g_break = BreakState::back;
        return true;
    }
    case BreakState::back:
    default:
        // Get the station back to its own song. After a search that found nothing, the item passed by last can still be
        // on (a game song or a line of the DJ's): skip it until the station's voice plays your music again.
        if (on_air_here() && s_time < 4.0 && s_heard < 0.2) {
            if (s_wait > 0.0) return true;
            const bool song = length() >= kSongMin;
            if (song && fm::game_audio_custom_heard(60, g_break_station)) s_heard += dt;
            else { s_heard = 0.0; s_unheard += dt; }
            if (!song || s_unheard > 0.7) skip();
            return true;
        }
        logf("break: back to your music after %.1f s", s_time);
        g_break = BreakState::idle;
        g_break_station = -1;
        return false;
    }
}

void VISE_CALL on_tick(void*, double dt)
{
    flush_log_to_host();
    if (!g_engine_started) return;
    g_last_tick_ms = GetTickCount64();
    for (size_t i = 0; i < fm::kMaxExtraStations; ++i)
        if (g_xeng[i]) {
            g_xeng[i]->heartbeat();
            if (i < g_extras.size() && g_xeng[i]->media_source(g_xeng[i]->station_index())) g_xeng[i]->request_media();   // its app: it is the source
        }
    if (g_game_sound) fm::real_station_tick();
    if (g_world_dirty.exchange(false) && g_game_sound) apply_world_own();   // world settings from the Stations page

    const vise::game::NativeInvoker inv(g_host);

    // The game's output size: VISE's overlay draws in the game's picture, which can be bigger than the
    // window when a runner scales it down (Nerr: 3840x2160 shown in a smaller window). Checked every 2 s.
    {
        static double res_timer = 0.0;
        res_timer -= dt;
        if (res_timer <= 0.0) {
            res_timer = 2.0;
            alignas(16) int32_t w[4] = {}, h[4] = {};
            inv.call<void>(N::GRAPHICS::GET_ACTUAL_SCREEN_RESOLUTION, &w[0], &h[0]);
            const bool ok = w[0] >= 640 && h[0] >= 360 && w[0] <= 16384 && h[0] <= 16384;
            if ((ok ? w[0] : 0) != g_game_w || (ok ? h[0] : 0) != g_game_h) {
                g_game_w = ok ? w[0] : 0;
                g_game_h = ok ? h[0] : 0;
                const HWND gw = static_cast<HWND>(fm::overlay_game_window());
                RECT rc{};
                if (gw) GetClientRect(gw, &rc);
                logf("overlay: game picture %dx%d, game window %ldx%ld%s", w[0], h[0], rc.right, rc.bottom,
                     ok ? "" : " (picture size not usable: the bars follow the window)");
            }
        }
    }

    // Game paused? The game timer stops (and frame time drops to 0) while the pause menu is open.
    {
        const int32_t gt = inv.call<int32_t>(N::MISC::GET_GAME_TIMER);
        const float ft = inv.call<float>(N::MISC::GET_FRAME_TIME);
        if (gt + 5000 < g_last_game_timer) {   // game timer went back: a save was (re)loaded
            g_restore_pending = true;
            g_restore_wait = 0.0;
            logf("custom-radio: new game session detected");
        }
        if (gt == g_last_game_timer) g_timer_still += dt; else g_timer_still = 0.0;
        g_last_game_timer = gt;
        const bool paused = ft <= 0.0f || g_timer_still > 0.15;
        if (paused != g_game_paused) {
            g_game_paused = paused;
            logf("custom-radio: game %s (timer %d, frame time %.4f)", paused ? "paused" : "resumed", gt, ft);
        }
    }
    const bool focused = game_focused();
    poll_pad();
    g_last_input.update(focused, WORD(g_pad_now & ~g_pad_prev), g_pad_stick, g_lt > 60 || g_rt > 60, GetTickCount64());

    // Vehicle state through natives.
    vise::NativeHandle veh{};
    const auto ped = inv.call<vise::NativeHandle>(N::PLAYER::PLAYER_PED_ID);
    if (ped.valid()) veh = inv.call<vise::NativeHandle>(N::PED::GET_VEHICLE_PED_IS_USING, ped, false);
    // A bicycle has no radio: on one you hear what you heard on foot (headphones, speakers), and the radio wheel
    // works as it does on foot. Counting it as a car stopped Custom on a BMX with headphones on (#87, #85).
    static vise::NativeHandle s_bike_checked{};
    static bool s_bike = false, s_bicycle = false;
    static int s_radioless = 0;        // checks in a row the game said this vehicle has no radio
    static double s_radio_check = 0.0;
    if (veh.valid() && !same(veh, s_bike_checked)) {
        s_bike_checked = veh;
        const auto model = inv.call<uint32_t>(N::ENTITY::GET_ENTITY_MODEL, veh);
        s_bicycle = model && inv.call<bool>(N::VEHICLE::IS_THIS_MODEL_A_BICYCLE, model);
        s_radioless = 0;
        s_radio_check = 0.0;
        s_bike = s_bicycle;
        if (s_bike) logf("custom-radio: on a bicycle (no radio of its own): Custom plays as on foot");
    } else if (!veh.valid()) {
        s_bike_checked = {};
        s_bike = s_bicycle = false;
        s_radioless = 0;
    }
    // The game's own "does it have a radio" covers what the model check misses (#96). Asked again every second and
    // only once fully seated, so a car's answer while still getting in never takes its radio away.
    if (veh.valid() && !s_bicycle && (s_radio_check -= dt) <= 0.0) {
        s_radio_check = 1.0;
        const bool seated = inv.call<bool>(N::PED::IS_PED_IN_VEHICLE, ped, veh, false);
        const auto has_radio = seated ? inv.try_call<bool>(N::AUDIO::DOES_PLAYER_VEH_HAVE_RADIO) : std::nullopt;
        s_radioless = has_radio.has_value() && !*has_radio ? std::min(s_radioless + 1, 2) : 0;
        const bool none = s_radioless >= 2;
        if (none != s_bike) logf("custom-radio: %s", none ? "this vehicle has no radio of its own: Custom plays as on foot"
                                                          : "this vehicle has a radio after all");
        s_bike = none;
    }
    const bool in_vehicle = veh.valid() && !s_bike;

    // Input.
    // Only the pause sidebar can enter Custom Radio Settings. The game
    // owns pause and navigation outside drafts. Sample editor input only while active.
    volume_saves.flush(GetTickCount64());
    const bool native = service_pause_menu(g_game_paused, focused);
    // Still sample edges while paused so closing Settings cannot replay them.
    static PlaybackGate playback_gate;
    const bool input=playback_gate.sample(playback_input_allowed(focused,g_game_paused,native),g_pad_now);
    const bool k_toggle = (g_keys.pressed(g_cfg.key_toggle, focused) || pad_combo(g_cfg.pad_toggle)) && input;
    const bool k_next = (g_keys.pressed(g_cfg.key_next, focused) || pad_combo(g_cfg.pad_next)) && input;
    const bool k_prev = (g_keys.pressed(g_cfg.key_prev, focused) || pad_combo(g_cfg.pad_prev)) && input;
    const bool k_pause = (g_keys.pressed(g_cfg.key_pause, focused) || pad_pause_pressed(GetTickCount64())) && input;
    const bool k_ntrack = (g_keys.pressed(g_cfg.key_next_track, focused) || pad_combo(g_cfg.pad_next_track)) && input;
    const bool k_ptrack = (g_keys.pressed(g_cfg.key_prev_track, focused) || pad_combo(g_cfg.pad_prev_track)) && input;
    const bool k_up = (g_keys.pressed(g_cfg.key_vol_up, focused) || pad_combo(g_cfg.pad_vol_up)) && input;
    const bool k_down = (g_keys.pressed(g_cfg.key_vol_down, focused) || pad_combo(g_cfg.pad_vol_down)) && input;
    const bool k_shuffle = (g_keys.pressed(g_cfg.key_shuffle, focused) || pad_combo(g_cfg.pad_shuffle)) && input;
    // The anytime repeat on the wheel's hold-to-repeat button (say both on Square) must not also
    // fire on the open wheel: the press toggled it on and the hold toggled it off again, so repeat
    // never stuck on the wheel. That case is handled with the wheel holds below.
    const bool pad_repeat_on_hold = g_cfg.pad_repeat && g_cfg.pad_repeat == g_cfg.pad_wheel_hold_repeat;
    const bool k_repeat = (g_keys.pressed(g_cfg.key_repeat, focused) ||
                           (!pad_repeat_on_hold && pad_combo(g_cfg.pad_repeat))) && input;
    check_youtube_txt();
    take_added_youtube();
    take_server_lists();
    static double s_remember = 10.0;
    if ((s_remember -= dt) <= 0.0) { s_remember = 10.0; if (g_active) remember_position(false); }
    fm::logo_off_tick(dt, !(g_custom_live || g_custom_here));
    if (fm::logo_pictures_failed() && !g_logo_hook) {
        if (g_cfg.logo_hook) {
            logf("logo: VISE can't show it; the plugin puts the logo in itself (logo_hook=1)");
            start_logo_hook();
        } else {
            static bool s_said = false;
            if (!s_said) { s_said = true; logf("logo: VISE can't show it here; logo_hook=1 in radio.ini puts it in the old way"); }
        }
    }
    // The music folder got its first songs and Custom had no Local Music source: add it.
    if (!g_has_local && g_local_songs.load()) {
        fm::Station local;
        local.name = L"Local Music";
        if (int idx=g_engine.add_station(local); idx >= 0) {
            source_arrived(idx,"local");
            g_has_local = true;
            note("Local Music added to Custom");
            logf("custom-radio: the music folder got songs: Local Music added as a source");
        }
    }
    if (k_shuffle) {
        g_cfg.shuffle = !g_cfg.shuffle;
        g_engine.set_shuffle(g_cfg.shuffle);
        logf("custom-radio: shuffle %s", g_cfg.shuffle ? "on" : "off");
        note(g_cfg.shuffle ? "Shuffle on" : "Shuffle off");
    }
    if (k_repeat) toggle_repeat("shortcut");

    if (k_toggle && !g_cfg.radio_off_mode) {
        g_custom_on = !g_custom_on;
        logf("custom-radio: Custom radio %s", g_custom_on ? "ON" : "OFF");
        if (g_custom_on) announce();
    }
    // Song/pause buttons only while Custom is tuned AND the car radio is on (state from the last tick).
    // With game sound also while Custom plays from a speaker or a parked car near you (last tick).
    // (Custom tuned near you counts even while paused, so the same button resumes it.)
    // On foot (headphones) Custom's voice can pause for a moment between songs, and a key pressed then
    // was ignored. Keep taking keys for 10 s after the last sound there; a car or a speaker tuned to
    // Custom counts as before.
    const bool custom_selected_prev = g_custom_live || g_custom_here || x_here() ||
        (g_game_sound && !in_vehicle && fm::game_audio_custom_heard(10000));
    // A group of yours (several sources): the source button switches between them, as on Custom.
    const int cur_sources = cur_engine().visible_count();
    const fm::SourceOf key_source = k_next || k_prev
        ? fm::key_source(g_ctl, cur_sources, custom_selected_prev, g_engine.visible_count()) : fm::SourceOf::none;
    if (key_source == fm::SourceOf::station) switch_group_source(k_next);
    // (A station of your own with one source: no source switch on it.)
    if (key_source == fm::SourceOf::custom) {
        if (k_next) g_engine.next_station(); else g_engine.prev_station();
        resume_after_pause("switched source");
        announce();
        remember_source();
        g_engine.request_media();
        g_source_ms = GetTickCount64();
        if (g_cfg.now_playing) g_np.source_switched(-1, g_engine.now_playing_seq(), g_source_ms);
    }

    if (k_pause && custom_selected_prev) { g_user_paused = !g_user_paused; logf("custom-radio: %s", g_user_paused ? "paused" : "playing"); }

    // Observe the game's wheel and speaker queries even if text replacement
    // is off. The observer returns the original labels in compatibility mode.
    if (g_cfg.wheel_mode && g_text_state == 0) fm::song_hook_install(&logf);
    if (g_cfg.wheel_mode && g_text_state == 0 && !g_cfg.custom_text) {
        g_text_state = 2;
        fm::wheel_set_label(kTemplateLabel);
        logf("custom-radio: custom_text=0, Custom uses a borrowed name");
    }
    if (g_cfg.wheel_mode && g_text_state == 0) {
        if (fm::meta_hook_install(&logf)) fm::world_mix_install_station_lists(&logf);
        g_text_state = fm::text_hook_install(&logf, kTemplateLabel) ? 1 : 2;
        fm::wheel_set_label(kTemplateLabel);   // fallback until our own label works
    }
    if (g_text_state == 1) {
        // Asking the game whether the model label exists makes it look the label up (read only).
        (void)inv.call<bool>(N::HUD::DOES_TEXT_LABEL_EXIST, kTemplateLabel);
        if (fm::text_hook_have_template()) {
            const std::string name = g_cfg.station_name.empty() ? std::string("Custom") : g_cfg.station_name;
            if (fm::text_hook_build(&logf, name)) {
                // Ask the game itself whether Custom's label now resolves; only use it if it does.
                const bool ok = inv.call<bool>(N::HUD::DOES_TEXT_LABEL_EXIST, fm::kCustomLabel);
                logf("custom-radio: Custom text label check: %s", ok ? "exists" : "MISSING, hook turned off");
                if (ok) fm::wheel_set_label(fm::kCustomLabel);
                if (ok) fm::wheel_extra_own_labels(true);   // Each station's own name
                else fm::text_hook_disable();
            }
            g_text_state = 2;
        } else if (++g_text_tries > 600) {
            logf("custom-radio: text model never looked up; Custom will show a borrowed name");
            g_text_state = 2;
        }
    }

    // Now playing: put the current song in Custom's wheel label when it changes.
    if (g_cfg.wheel_mode && (g_cfg.show_song || g_cfg.song_lines) && g_text_state == 2 && fm::text_hook_ready()) {
        const unsigned seq = g_engine.now_playing_seq();
        if (seq != g_song_seq) {
            g_song_seq = seq;
            const fm::NowPlaying np = g_engine.now_playing();
            if (g_cfg.show_song) {
                const std::string label = wheel_label(np);
                const bool ok = fm::text_hook_set(label);
                if (!g_song_logged || !ok) {
                    logf("custom-radio: wheel label %s \"%s\"", ok ? "now shows songs, e.g." : "could not be set to", label.c_str());
                    g_song_logged = true;
                }
            }
            if (g_cfg.song_lines) {
                const std::string title = np.text.empty() ? std::string() : cut_text(np.title);
                const std::string artist = np.text.empty() ? std::string() : cut_text(np.artist);
                fm::text_hook_set_song(title, artist);
            }
        }
        // Chunk B: each station of your own (with its own music) has its own title and artist lines.
        static unsigned s_xseq[fm::kMaxExtraStations] = {};
        static bool s_xset[fm::kMaxExtraStations] = {};
        if (g_cfg.song_lines)
            for (size_t i = 0; i < g_extras.size() && i < (size_t)fm::kMaxExtraStations; ++i) {
                if (!g_xeng[i]) continue;
                const unsigned xs = g_xeng[i]->now_playing_seq();
                // A group of stations: the station playing and its place in the group, then its song on one line.
                const int m = g_xeng[i]->visible_count() > 1 ? group_member(int(i)) : -1;
                if (m >= 0) {
                    static std::string s_line[fm::kMaxExtraStations];
                    static unsigned long long s_wait[fm::kMaxExtraStations] = {};
                    const std::string line = cut_text(g_extras[i].members[m].name) + " (" +
                        std::to_string(g_xeng[i]->visible_pos(g_xeng[i]->station_index()) + 1) + " of " +
                        std::to_string(g_xeng[i]->visible_count()) + ")";
                    const auto now = GetTickCount64();
                    const bool switched = line != s_line[i], waited = s_wait[i] && now >= s_wait[i];
                    if (s_xset[i] && xs == s_xseq[i] && !switched && !waited) continue;
                    // Just switched: the song is still the last station's until the player has the new one.
                    const bool old_song = s_xset[i] && switched && xs == s_xseq[i];
                    s_wait[i] = old_song ? now + 3000 : 0;
                    s_line[i] = line;
                    s_xset[i] = true;
                    s_xseq[i] = xs;
                    fm::text_hook_set_song(line, old_song ? std::string() : cut_text(g_xeng[i]->now_playing().text), int(i) + 1);
                    continue;
                }
                if (s_xset[i] && xs == s_xseq[i]) continue;
                s_xset[i] = true;
                s_xseq[i] = xs;
                const fm::NowPlaying xnp = g_xeng[i]->now_playing();
                const std::string title = xnp.text.empty() ? std::string() : cut_text(xnp.title);
                const std::string artist = xnp.text.empty() ? std::string() : cut_text(xnp.artist);
                fm::text_hook_set_song(title, artist, int(i) + 1);
            }
    }
    fm::song_hook_report(&logf);

    // Game sound not hooked at startup (the game may not be fully loaded yet): try again once a second.
    if (g_game_sound_tries > 0 && (g_game_sound_retry -= dt) <= 0.0) {
        g_game_sound_retry = 1.0;
        --g_game_sound_tries;
        g_game_sound = hook_game_sound();
        if (g_game_sound) { g_game_sound_tries = 0; logf("game-sound: hooked on a later try"); }
        else if (fm::real_station_gave_up()) g_game_sound_tries = 0;
        if (!g_game_sound && g_game_sound_tries == 0) logf("game-sound: gave up; Custom uses the plugin's own player");
        apply_game_sound();
    }

    // Radio wheel: add Custom once the name is settled (retries a few times, then gives up). Waits while
    // game sound is still being hooked: the copied station is built differently with and without it.
    custom_wheel_tick(inv);
    if (g_cfg.wheel_mode && g_text_state == 2 && g_wheel_fails < 5 && g_game_sound_tries == 0) {
        g_wheel_retry -= dt;
        if (g_wheel_retry <= 0.0) {
            g_wheel_retry = 2.0;
            fm::wheel_keep_genre(&logf);
            if (!fm::wheel_custom_on_wheel()) {
                if (fm::wheel_inject(&logf)) {
                    g_wheel_fails = 0;
                    fm::meta_hook_set_custom_settings(fm::wheel_custom_settings());
                    for (size_t i = 0; i < g_extras.size(); ++i) {   // (one the wheel didn't take: Custom)
                        void* st = fm::wheel_extra_settings(int(i) + 1);
                        fm::meta_hook_set_station_settings(g_extras[i].hash, st ? st : fm::wheel_custom_settings());
                    }
                    for (uint32_t hh : g_absent_hashes) fm::meta_hook_set_station_settings(hh, fm::wheel_custom_settings());
                }
                else if (in_vehicle && ++g_wheel_fails == 5)
                    logf("custom-radio: wheel unavailable; assign or use Toggle Custom Radio in Settings");
            }
        }
    }

    // First observing an already-tuned car (including a restored game) is
    // not a request to take control of an external player.
    static vise::NativeHandle previous_car{};
    const bool same_car = in_vehicle && same(veh,previous_car);
    static VehicleMusic music;
    const bool car_music = g_cfg.wheel_mode && g_spotify_station >= 0;
    if (!same_car) {
        music.enter(car_music && g_cfg.spotify_auto_car && in_vehicle && g_engine.select_station(g_spotify_station));
        if (music.active) {
            if (!g_cfg.spotify_keep_pause) g_user_paused = false;
            g_restore_pending = false;
            g_np.radio_ms = 0;
            logf("auto-radio: Spotify selected on vehicle entry");
        }
    }
    // The live setting changes the Spotify output policy, never the
    // game's tuning. Other sources and world speakers keep their routing.
    const bool follow_power = car_music && g_cfg.spotify_follow_game_radio &&
                              g_engine.station_index()==g_spotify_station;
    static int last_power_mode=-1;
    if (last_power_mode != int(g_cfg.spotify_follow_game_radio)) {
        last_power_mode = int(g_cfg.spotify_follow_game_radio);
        logf("spotify: follow car radio power %s", last_power_mode ? "ON" : "OFF (parked fade)");
    }
    g_engine.set_spotify_follow_power(g_cfg.wheel_mode && g_cfg.spotify_follow_game_radio);
    previous_car = veh;
    const auto prior_station = g_last_station_hash;
    const bool radio_was_off = g_radio_on_last == 0;
    const bool was_custom = g_custom_live;
    const bool restoring = g_restore_pending;
    bool selected = false;
    if (g_cfg.wheel_mode) {
        if (in_vehicle) {
            // The second station plays Custom's music, so it counts as Custom here.
            const uint32_t h_game = inv.call<uint32_t>(N::AUDIO::_GET_PLAYER_RADIO_STATION_HASH);
            uint32_t h = station_as_custom(h_game);   // (a blank just after Custom is still Custom, below)
            static uint32_t s_last_game_hash = 0;
            if (h != g_last_station_hash || h_game != s_last_game_hash) {
                const ExtraStation* xs = extra_by_hash(h_game);
                logf("custom-radio: game radio station %08X%s%s%s (wheel current=clone: %d)", h_game,
                     h_game == fm::kCustomHash ? " = Custom" : xs ? " = your station " : "", xs ? xs->name.c_str() : "",
                     xs && h == fm::kCustomHash ? " (no songs: plays as Custom)" : "", fm::wheel_custom_is_current() ? 1 : 0);
                g_last_station_hash = h;
                s_last_game_hash = h_game;
            }
            // Getting back in, the game reads "no station" for a moment before Custom again. Taken as a switch,
            // it stopped Custom and paused Spotify, which then stayed paused. A blank of under 0.75 s after
            // Custom is still Custom.
            {
                static uint32_t s_tuned = 0;
                static double s_blank = 0.0;
                if (h != 0) { s_tuned = h; s_blank = 0.0; }
                else {
                    s_blank += dt;
                    if (s_tuned == fm::kCustomHash && s_blank < 0.75 && (same(veh, g_custom_veh) || !g_custom_veh.valid()))
                        h = fm::kCustomHash;
                }
            }
            // The car radio can be switched off with Custom still the tuned station: don't play then.
            const bool on = inv.call<bool>(N::AUDIO::_GET_ENTITY_RADIO_IS_ON, veh);
            if ((int)on != g_radio_on_last) {
                logf("custom-radio: car radio %s", on ? "on" : "off");
                if (on && g_radio_on_last == 0 && !(car_music && g_cfg.spotify_keep_pause &&
                    g_engine.station_index() == g_spotify_station)) resume_after_pause("car radio on");
                if (on && g_radio_on_last == 0 && g_cfg.now_playing) g_np.radio_ms = GetTickCount64();
                if (!on) g_np.radio_ms = 0;
                g_radio_on_last = on;
            }
            // Switched to another station (on the wheel, any station): its song too.
            const bool autoplay = music.follow(h, on);
            if (autoplay) g_np.radio_ms = 0;
            if (!autoplay && on) g_np.tuned(h, g_cfg.now_playing != 0, GetTickCount64());
            // "Now playing" card for the song on the radio just turned on: Custom's and your stations' come from
            // their engines (below, with the overlay; the game has no song text for them, and the plugin's own
            // lookups don't get its lines), a game station's from the lines the game has for it. The game may
            // need a moment after the radio comes on; talk, ads or no song for 6 s: no card.
            if (g_np.radio_ms && on && h != 0 && h != fm::kCustomHash && !extra_by_hash(h) && fm::text_hook_ready()) {
                if (GetTickCount64() - g_np.radio_ms > 6000) {
                    g_np.radio_ms = 0;
                } else {
                    // Our own metadata lookup is not an open wheel.
                    const fm::SongLookupScope lookup;
                    const uint32_t ts = inv.call<uint32_t>(N::AUDIO::_FIND_ENTITY_RADIO_SONG_TEXT, veh);
                    const uint32_t ta = inv.call<uint32_t>(N::AUDIO::_FIND_ENTITY_RADIO_ARTIST_TEXT, veh);
                    const std::string title = ts ? fm::text_hook_lookup(ts) : std::string();
                    if (!title.empty()) {
                        g_np.show({np_cut(title), np_cut(ta ? fm::text_hook_lookup(ta) : std::string())},
                                  fm::NowPlayingCard::kGameStation, GetTickCount64());
                        g_np.radio_ms = 0;
                        logf("custom-radio: now playing on the radio: %s%s%s", g_np.title.c_str(),
                             g_np.artist.empty() ? "" : " - ", g_np.artist.c_str());
                    }
                }
            }
            // Your stations as you tune them here, for the double-tap's "previous station" (game stations don't count).
            if (on && h_game && h_game != g_tap_last && (h_game == fm::kCustomHash || extra_by_hash(h_game))) {
                g_tap_prev = g_tap_last;
                g_tap_last = h_game;
                save_state();
            }
            // Double-tap D-pad Right (#117): the radio on and back to your previous station, or the station chosen in
            // the Stations tab (double_tap_target). D-pad Right alone (a combo with another button is someone's binding); two presses within
            // 0.35 s. The tune itself waits until it is safe: the game's tune call faulted on a car you were
            // getting out of and crashed the game a moment later (also seen after a load on 1.0.0). So it runs only
            // while you sit in the car (not getting in or out), the radio isn't retuning and that has held for
            // 0.4 s; otherwise it is dropped after 1.5 s. One faulted call turns the double-tap off until the
            // game restarts.
            {
                static uint64_t s_tap_ms = 0, s_pending_ms = 0;
                static uint32_t s_target = 0;   // chosen at the second tap
                static double s_seated = 0.0, s_pending = -1.0, s_safe = 0.0;
                static bool s_broken = false;
                s_seated = same(veh, previous_car_for_tap) ? s_seated + dt : 0.0;
                previous_car_for_tap = veh;
                const bool tap = (g_pad_now & XINPUT_GAMEPAD_DPAD_RIGHT) && !(g_pad_prev & XINPUT_GAMEPAD_DPAD_RIGHT) &&
                                 (g_pad_now & ~XINPUT_GAMEPAD_DPAD_RIGHT) == 0;
                if (tap && g_cfg.double_tap_custom && !g_game_paused && !s_broken) {
                    const uint64_t now_ms = GetTickCount64();
                    if (s_tap_ms && now_ms - s_tap_ms <= 350) {
                        s_tap_ms = 0;
                        s_pending = 0.0;
                        s_pending_ms = now_ms;
                        s_safe = 0.0;
                        s_target = double_tap_target(on ? h_game : 0);
                    } else {
                        s_tap_ms = now_ms;
                    }
                }
                // (counted by the clock: out of the car this code doesn't run, and a tap must not fire in the next car)
                if (s_pending >= 0.0) s_pending = (GetTickCount64() - s_pending_ms) / 1000.0;
                if (s_pending >= 0.0) {
                    const uint32_t target = s_target;
                    const bool sitting = inv.try_call<bool>(N::PED::IS_PED_SITTING_IN_VEHICLE, ped, veh).value_or(false);
                    const bool retuning = inv.try_call<bool>(N::AUDIO::IS_RADIO_RETUNING).value_or(true);
                    s_safe = sitting && !retuning && s_seated >= 2.0 && !g_game_paused ? s_safe + dt : 0.0;
                    if (on && h_game == target && target) {
                        s_pending = -1.0;   // already there: nothing to do
                    } else if (!target) {
                        logf("custom-radio: double-tap Right: not now (none of your stations is on the radio wheel)");
                        s_pending = -1.0;
                    } else if (s_safe >= 0.4) {
                        s_pending = -1.0;
                        const auto r = inv.try_call<bool>(N::AUDIO::_CHANGE_ENTITY_RADIO_STATION, veh, target, true, false);
                        if (!r.has_value()) s_broken = true;
                        logf("custom-radio: double-tap Right: radio on %s (%s)", station_label(target).c_str(),
                             !r.has_value() ? "call failed; double-tap off until the game restarts" : *r ? "ok" : "the game said no");
                    } else if (s_pending > 1.5) {
                        logf("custom-radio: double-tap Right: not now (%s)", !sitting ? "not sitting in the car"
                             : retuning ? "the radio is retuning" : "just got in");
                        s_pending = -1.0;
                    }
                }
            }
            const bool radio_off = !on;
            {   // the loop watch (Separate stations) counts only the station tuned here
                int tuned = -1;
                if (on && h_game == fm::kCustomHash) tuned = 0;
                else if (on)
                    for (size_t i = 0; i < g_extras.size(); ++i)
                        if (h_game == g_extras[i].hash) { tuned = int(i) + 1; break; }
                fm::real_station_set_tuned(tuned);
            }
            // Chunk B: one of your stations (with its own music) tuned here: the controls follow it.
            {
                int cur = -1;
                for (size_t i = 0; i < g_extras.size(); ++i)
                    if (h_game == g_extras[i].hash && g_xeng[i]) cur = (int)i;
                if (g_ctl.in_car(cur, on)) {
                    if (g_cur_x >= 0) logf("custom-radio: the controls follow your station %s", g_extras[g_cur_x].name.c_str());
                    if (on) resume_after_pause("another station");   // a pause is for the station you paused
                }
            }
            selected = fm::SpotifyPower::selected(follow_power,g_game_sound,on,h==fm::kCustomHash,
                           autoplay || (h==fm::kCustomHash && !radio_off) || g_custom_on);
            // The wheel's song lines: only this vehicle, and only while its radio plays Custom.
            fm::song_hook_set_player_vehicle(veh.lo, veh.hi);
            if (h == fm::kCustomHash && !radio_off) fm::song_hook_set_vehicle(veh.lo, veh.hi);
            else fm::song_hook_set_vehicle(0, 0);
            // Remember the player's choice (0 = radio still starting / off: ignored).
            if (!autoplay && h != 0 && !g_restore_pending && (h == fm::kCustomHash) != g_last_custom) {
                g_last_custom = h == fm::kCustomHash;
                if (g_last_custom && pending_source.empty()) remember_source();
                else save_state();
            }
            // After a load: if Custom was the last choice, note whether the game brought it back.
            if (g_restore_pending) {
                if (!g_last_custom) {
                    g_restore_pending = false;
                } else if (fm::wheel_custom_on_wheel()) {
                    g_restore_wait += dt;
                    if (h == fm::kCustomHash) {
                        g_restore_pending = false;
                        logf("custom-radio: the game restored Custom by itself");
                    } else if (g_restore_wait > 1.5) {
                        // Don't force it with _CHANGE_ENTITY_RADIO_STATION: on 1.0.2.1 that call
                        // can fail and then crash the game a moment later (null write in a game
                        // thread). Leave the station alone; Custom is one pick away on the wheel.
                        logf("custom-radio: the game did not restore Custom after the load; pick it on the wheel");
                        g_restore_pending = false;
                    }
                } else {
                    // Custom is the last choice but the wheel does not offer it: the wait
                    // would never end and would keep blocking every request to the player.
                    g_restore_pending = false;
                    logf("custom-radio: Custom is not on the wheel; the restore wait is over");
                }
            }

        } else if (g_restore_pending) {
            // On foot there is no car radio to restore: the wait would never end and
            // would keep blocking every request to the player.
            g_restore_pending = false;
            logf("custom-radio: on foot, no car radio to restore; the restore wait is over");
        }
    } else if (g_cfg.radio_off_mode) {
        if (in_vehicle) {
            const uint32_t h = inv.call<uint32_t>(N::AUDIO::_GET_PLAYER_RADIO_STATION_HASH);
            if (h != g_last_station_hash) {
                logf("custom-radio: game radio station hash %08X%s", h, h == kRadioOffHash ? " (OFF -> Custom)" : "");
                g_last_station_hash = h;
            }
            selected = h == kRadioOffHash;
        }
    } else {
        selected = g_custom_on;
    }

    // In seat-only mode retain an existing Spotify selection through
    // engine shutoff. Never start a stopped source or override a station.
    const bool seat_only = car_music && !follow_power && !g_cfg.spotify_exit_y &&
                           g_engine.station_index() == g_spotify_station;
    if (seat_only && same_car && was_custom && !selected && g_radio_on_last == 0 &&
        fm::SpotifyParkingTimer::retain(follow_power,g_cfg.spotify_exit_y,same_car,was_custom,
            false, inv.call<bool>(N::VEHICLE::GET_IS_VEHICLE_ENGINE_RUNNING,veh))) {
        selected = true;
        if (!radio_was_off) logf("spotify: keeping music until vehicle exit");
    }
    g_custom_live = selected && in_vehicle;
    if (in_vehicle) g_ctl.foot = false;
    else {
        // On foot the controls follow the radio whose wheel you used last (the game asked for its song lines). They
        // went to Custom, so a skip on a speaker tuned to one of your stations left that station's song alone.
        const int line = fm::song_hook_last_radio_station();   // 0 = Custom, 1.. = yours
        const int station = line > 0 && line <= (int)g_extras.size() && g_xeng[line - 1] ? line - 1 : -1;
        if (g_ctl.on_foot(station, fm::song_hook_last_radio_answer_ms(), GetTickCount64(),
                          station >= 0 && fm::game_audio_custom_heard(10000, line)) && g_cur_x >= 0)
            logf("custom-radio: the controls follow your station %s (the radio you use on foot)", g_extras[g_cur_x].name.c_str());
        fm::real_station_set_tuned(-1);
    }
    if (in_vehicle && !g_rename_notes.empty()) {   // a folder rename that failed at startup: told once you're in a car
        std::string all;
        for (const auto& n : g_rename_notes) all += (all.empty() ? "" : "\n") + n;
        g_rename_notes.clear();
        note(all);
    }
    const auto seen=std::max(fm::song_hook_last_call_ms(),fm::text_hook_wheel_open_ms());
    const auto radio_seen=fm::song_hook_last_radio_answer_ms();
    const auto now=GetTickCount64();
    static auto bindings=WheelBindings::discover();
    bindings.update(now);
    auto& openers=bindings.keys;
    static WheelSession session;
    const auto menu_seen=in_vehicle?seen:radio_seen;
    const bool allowed=input && g_cfg.wheel_mode;
    const bool held_opener=in_vehicle && openers.held();
    const bool toggle_key=std::any_of(openers.toggles.begin(),openers.toggles.end(),WheelKeys::down);
    const bool recent=menu_seen && now>=menu_seen && now-menu_seen<WheelSession::input_ms;
    const bool toggle_pending=toggle_key || openers.pending || openers.latched;
    const bool read_hud=allowed && (toggle_pending || ((held_opener || !in_vehicle) && (session.first || recent)));
    const auto hud=read_hud ? fm::quick_select_hud() : fm::WheelHud::unknown;
    const bool toggled=openers.toggle(allowed && in_vehicle,toggle_key,hud,now);
    const bool opener_held=held_opener || toggled;
    const auto previous_edge=session.fade.edge;
    const bool was_exiting=session.fade.exiting;
    const bool menu_open=session.update(allowed,in_vehicle,opener_held,menu_seen,now,hud);
    if(session.fade.edge && (session.fade.edge!=previous_edge || was_exiting!=session.fade.exiting)){
        logf("radio HUD: %s %s, quick-select %s, last query %llu ms ago",
             in_vehicle?"car":"speaker",session.fade.exiting?"exit":"enter",
             hud==fm::WheelHud::shown?"shown":hud==fm::WheelHud::hidden?"hidden":"unknown",
             static_cast<unsigned long long>(now-menu_seen));
    }
    // A missing wheel signal and a missing renderer look identical to the player.
    // Log only a sustained mismatch, not ordinary taps or each song query.
    static uint64_t blocked_since=0;
    if(!allowed || !in_vehicle || !opener_held || session.visible)blocked_since=0;
    else if(!blocked_since)blocked_since=now;
    else if(now>=blocked_since+2000){
        logf("radio HUD: opener held but no car HUD; quick-select=%s, recent metadata=%d",
             hud==fm::WheelHud::shown?"shown":hud==fm::WheelHud::hidden?"hidden":"unknown",recent);
        blocked_since=now+28000;
    }
    const bool wheel_open=menu_open && in_vehicle;
    const bool speaker_input=menu_open && !in_vehicle;
    WheelHolds::Fired held_on_wheel;
    {
        const bool wheel=wheel_open && our_live();
        const bool selected_for_skip=custom_selected_prev || speaker_input;
        const auto sample=seek_sample(session,in_vehicle,menu_open,our_live(),hud,menu_seen,now);
        // On foot (headphones, speakers) the song queries come in bursts with gaps of up to
        // 400 ms while the wheel stays on screen, so a 2-4 s hold would be cancelled by the first
        // gap. Use the shown HUD there, as seeking does; in a car too, where a low frame rate
        // spaces the queries out past the 120 ms check and taps were sometimes lost.
        const bool wheel_buttons=wheel_input_open(sample!=0,sample,now);
        held_on_wheel=wheel_holds.poll(input && wheel_buttons,g_pad_now,now);
        const int step=track_step((k_ntrack && selected_for_skip) || held_on_wheel.next_song,
                                  (k_ptrack && selected_for_skip) || held_on_wheel.prev_song,
                                  wheel_buttons,now,now);
        if(held_on_wheel.pause) {
            g_user_paused=!g_user_paused;
            logf("custom-radio: %s (held on the wheel)",g_user_paused?"paused":"playing");
        }
        if(held_on_wheel.repeat)toggle_repeat("held on the wheel");
        // Shared with the wheel's hold-to-repeat button: a press repeats only with the wheel
        // closed; on the open wheel the hold does it, once.
        else if(pad_repeat_on_hold && input && !wheel_buttons && pad_combo(g_cfg.pad_repeat))toggle_repeat("shortcut");
        const auto held_key=[&](int key){return focused && key && (GetAsyncKeyState(key)&0x8000);};
        const int seek=wheel_seek.poll(allowed && sample && (g_active || x_here()) && !g_user_paused && !step,sample,now,g_lt,g_rt,
                                       held_key(g_cfg.key_scrub_fwd),held_key(g_cfg.key_scrub_back),g_cfg.scrub_step);
        if(step) {
            if(step>0)cur_engine().next_track(); else cur_engine().prev_track();
            g_np.skipped(g_cur_x,now);
            logf("custom-radio: %s track (%s%s)",step>0?"next":"previous",g_cur_x>=0?"your station ":"Custom",
                 g_cur_x>=0?g_extras[g_cur_x].name.c_str():"");
        }else if(seek)cur_engine().seek_by(seek*1000);
    }

    // Out of the car: keep playing from it while its radio stays on (engine running) on Custom,
    // quieter with distance (the game's own car radio does the same).
    bool outside = false;
    float gain = 1.0f;
    int src_kind = 0;           // where Custom is heard from: 1 = the car (from outside), 2 = a radio object
    float local_distance = 0.f;
    vise::Vec3 src_pos{};
    const vise::Vec3 me = ped.valid() ? inv.call<vise::Vec3>(N::ENTITY::GET_ENTITY_COORDS, ped, true) : vise::Vec3{};
    auto dist = [](const vise::Vec3& a, const vise::Vec3& b) {
        return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z));
    };
    static ExitGesture exitY;
    const bool spotify_car = car_music && g_engine.station_index() == g_spotify_station;
    const bool virtualCar = spotify_car && g_cfg.play_outside;
    bool parked_custom = false;
    static fm::SpotifyParkingTimer parked_timer;
    static vise::NativeHandle finished_car{};
    const auto exclude_car = [&](vise::NativeHandle car) {
        finished_car=car;
        g_radio_scan=0.0;
        g_custom_speaker_near=false;
        g_radio_found=false;
    };
    if (finished_car.valid() && (in_vehicle || !spotify_car || follow_power))
        exclude_car({});
    if (seat_only && !in_vehicle && g_custom_veh.valid()) {
        exclude_car(g_custom_veh);
        g_custom_veh={};
        logf("spotify: stopped at vehicle exit (seat only)");
    }
    const bool allowExit = !follow_power && virtualCar && g_cfg.spotify_exit_y &&
        !ExitGesture::tuned_away(in_vehicle, g_custom_live, g_radio_on_last == 1, g_last_station_hash, fm::kCustomHash);
    if (!allowExit) exitY = {};
    const bool keepCar = allowExit && exitY.update(GetTickCount64(),
        focused && !wheel_open && !g_game_paused && (g_pad_now & ~g_pad_prev & XINPUT_GAMEPAD_Y),
        in_vehicle, in_vehicle && !same_car, g_custom_live || (was_custom && (!in_vehicle || same_car)), g_cfg.spotify_double_tap);
    // The game cuts power before the ped is fully out. Keep the current song
    // going through that short interval, but never start a paused player.
    const bool fadingExit = keepCar && in_vehicle && same_car && g_active &&
        !g_user_paused && !g_game_paused && same(g_custom_veh, veh) &&
        (g_last_station_hash == fm::kCustomHash || g_last_station_hash == 0 || g_radio_on_last == 0);
    if (fadingExit && !selected) selected = true;

    if (g_cfg.wheel_mode && in_vehicle) {
        // Remember the car while Custom plays in it. The game can switch the radio's on-flag off
        // while the player is still climbing out, so only forget it for another station / car.
        if (g_custom_live) { g_custom_veh = veh; g_outside_grace = 1.0; }
        else if (!same(g_custom_veh, veh) || (!keepCar && g_last_station_hash != 0 && g_last_station_hash != fm::kCustomHash))
            g_custom_veh = {};
    } else if ((!g_game_sound || virtualCar) && g_cfg.wheel_mode && g_cfg.play_outside && g_custom_veh.valid() && ped.valid()) {
        const bool exists = inv.call<bool>(N::ENTITY::DOES_ENTITY_EXIST, g_custom_veh);
        if (!exists) exitY = {};
        const bool engine = exists && inv.call<bool>(N::VEHICLE::GET_IS_VEHICLE_ENGINE_RUNNING, g_custom_veh);
        const bool on = exists && inv.call<bool>(N::AUDIO::_GET_ENTITY_RADIO_IS_ON, g_custom_veh);
        const uint32_t st = exists ? inv.call<uint32_t>(N::AUDIO::_GET_ENTITY_RADIO_STATION, g_custom_veh) : 0;
        const uint32_t tuned = exists ? inv.call<uint32_t>(N::AUDIO::_GET_ENTITY_TUNED_RADIO_STATION, g_custom_veh) : 0;
        static int s_last_log = -1;
        const int key = int(exists) | engine << 1 | on << 2 | (st == fm::kCustomHash) << 3 | (tuned == fm::kCustomHash) << 4;
        if (key != s_last_log) {
            s_last_log = key;
            logf("custom-radio: out of the car: exists %d engine %d radio on %d station %08X tuned %08X", exists, engine,
                 on, st, tuned);
        }
        // The game's own "radio on" flag follows the car radio (it goes off with the engine);
        // GET_IS_VEHICLE_ENGINE_RUNNING reads 0 for a parked car with the engine left on.
        (void)engine;
        const bool radio = on && (st == fm::kCustomHash || tuned == fm::kCustomHash);
        parked_custom = radio;
        if (radio) g_outside_grace = 1.0; else g_outside_grace -= dt;   // ride out a brief flicker
        if (exists && (virtualCar ? fm::SpotifyPower::outside(follow_power, radio, keepCar) : g_outside_grace > 0.0)) {
            src_pos = inv.call<vise::Vec3>(N::ENTITY::GET_ENTITY_COORDS, g_custom_veh, true);
            src_kind = 1;
            outside = true;
            if (virtualCar && dist(me, src_pos) >= (follow_power ? kSpeakerHearing : std::max(5.0f, g_cfg.outside_range))) {
                if (!follow_power) exclude_car(g_custom_veh);
                gain = 0.0f; // Never publish full gain on the tick that stops parked playback.
                logf("custom-radio: Spotify parked range reached (%.1f m)", follow_power ? kSpeakerHearing : g_cfg.outside_range);
                exitY = {};
                g_custom_veh = {};
                outside = false;
                src_kind = 0;
            }
        } else {
            g_custom_veh = {};
        }
    } else if (!in_vehicle) {
        g_custom_veh = {};
    }
    const bool timed_car = virtualCar && !follow_power && src_kind == 1 && keepCar;
    const bool was_armed = parked_timer.armed && parked_timer.setting==g_cfg.spotify_parked_seconds;
    const float timer_gain = parked_timer.update(std::uint32_t(g_last_game_timer),timed_car,
        !g_game_paused && !g_user_paused && (focused || !g_cfg.pause_unfocused),g_cfg.spotify_parked_seconds);
    if (parked_timer.armed && !was_armed)
        logf("spotify: parked timer started (%d seconds)",g_cfg.spotify_parked_seconds);
    if (timed_car && timer_gain<=0.f) {
        logf("spotify: parked timer expired (%d seconds)",g_cfg.spotify_parked_seconds);
        exclude_car(g_custom_veh);
        exitY={}; g_custom_veh={}; parked_timer={};
        outside=false; src_kind=0; gain=0.f;
    }
    // Radios in the world (portable speakers, stereos) tuned to Custom: play from the nearest one,
    // unless Custom already plays in the car you're in. Checked 4 times a second.
    // With game sound the game plays them itself; the scan then only tells the song-name hook which
    // radios are on Custom.
    if (g_cfg.wheel_mode && fm::RadioPriority::allow_speakers(g_game_sound, g_cfg.play_from_radios,
                                                               in_vehicle, g_custom_live) && ped.valid()) {
        g_radio_scan -= dt;
        if (g_radio_scan <= 0.0) {
            g_radio_scan = 0.25;
            g_radio_found = false;
            std::vector<std::pair<uint64_t, uint64_t>> on_custom;
            bool custom_in_range = false;   // a speaker on Custom close enough to hear (game sound)
            static std::vector<std::pair<fm::RadioObject, long long>> s_seen;   // last state per object, for the log
            for (const fm::RadioObject& o : fm::radio_objects_list()) {
                const vise::NativeHandle h{o.lo, o.hi};
                // The just-stopped car may also be reported as a world radio.
                if (finished_car.valid() && same(finished_car,h)) continue;
                long long key = 0;
                uint32_t st = 0;
                vise::Vec3 p{};
                if (!inv.call<bool>(N::ENTITY::DOES_ENTITY_EXIST, h)) {
                    fm::radio_objects_forget(o);
                } else {
                    const bool on = inv.call<bool>(N::AUDIO::_GET_ENTITY_RADIO_IS_ON, h);
                    st = inv.call<uint32_t>(N::AUDIO::_GET_ENTITY_RADIO_STATION, h);
                    key = 1 | (on ? 2 : 0) | (st == fm::kCustomHash ? 4 : 0) | (long long)st << 8;
                    if (on && st == fm::kCustomHash) {
                        on_custom.push_back({o.lo, o.hi});
                        // Far-away speakers on Custom don't keep your music running.
                        if (g_game_sound && !custom_in_range &&
                            dist(me, inv.call<vise::Vec3>(N::ENTITY::GET_ENTITY_COORDS, h, false)) <= kSpeakerHearing)
                            custom_in_range = true;
                    }
                    if (on && st == fm::kCustomHash && !g_game_sound) {
                        p = inv.call<vise::Vec3>(N::ENTITY::GET_ENTITY_COORDS, h, false);
                        const float d = dist(me, p);
                        if (!g_radio_found || d < g_radio_dist) { g_radio_found = true; g_radio_dist = d; g_radio_pos = p; }
                    }
                }
                auto it = std::find_if(s_seen.begin(), s_seen.end(), [&](const auto& e) { return e.first.lo == o.lo && e.first.hi == o.hi; });
                if (it == s_seen.end()) { s_seen.push_back({o, -1}); it = s_seen.end() - 1; }
                if (it->second != key) {
                    it->second = key;
                    if (key == 0) logf("radios: a radio object is gone");
                    else logf("radios: radio object %016llX: %s%s (station %08X)", (unsigned long long)o.hi, key & 2 ? "on" : "off",
                              key & 4 ? ", on Custom" : "", st);
                }
            }
            if (s_seen.size() > 64) s_seen.erase(s_seen.begin(), s_seen.begin() + 32);
            fm::song_hook_set_radios(on_custom);
            g_custom_speaker_near = custom_in_range;
        }
        if (g_radio_found) {
            const float range = std::max(5.0f, g_cfg.radio_range);
            const float d = dist(me, g_radio_pos);
            // Use the radio if it is the better-placed source (closer for its own range than the car).
            const bool use = src_kind == 0 ||
                             d / range < dist(me, src_pos) / std::max(5.0f, g_cfg.outside_range);
            if (use && d < range) { src_kind = 2; src_pos = g_radio_pos; outside = true; }
        }
    } else {
        g_radio_found = false;
    }

    // Heard from a source in the world: volume by distance, and where it comes from.
    fm::SpatialParams sp{};
    if (src_kind != 0 && ped.valid()) {
        const bool car = src_kind == 1;
        const float range = std::max(5.0f, car ? g_cfg.outside_range : g_cfg.radio_range);
        const float d = dist(me, src_pos);
        if (car && virtualCar) {
            const bool game_distance = g_game_sound && parked_custom && !g_engine.spotify_fallback();
            gain = follow_power ? 1.f : fm::parked_spotify_gain(d, range, g_cfg.outside_volume, game_distance);
            gain *= timer_gain;
            local_distance = timer_gain * fm::parked_spotify_gain(d, range, g_cfg.outside_volume, false);
        } else {
            // Preserve the existing falloff for world speakers and other players.
            const float law = 1.5f / std::max(1.5f, d);
            const float edge = std::clamp((range - d) / (0.3f * range), 0.0f, 1.0f);
            gain = std::clamp(car ? g_cfg.outside_volume : g_cfg.radio_volume, 0.0f, 1.0f) * law * edge * edge;
        }
        if (g_cfg.spatial_sound) {
            // Which way you face: from the camera to your character (third person); in first person
            // (camera on the character) from the camera's rotation, z = heading in radians.
            const vise::Vec3 cam = inv.call<vise::Vec3>(N::CAMERA::GET_FINAL_RENDERED_CAM_COORD);
            float fx = me.x - cam.x, fy = me.y - cam.y;
            float flen = std::sqrt(fx * fx + fy * fy);
            const char* how = "camera to you";
            if (flen < 0.4f) {
                const vise::Vec3 rot = inv.call<vise::Vec3>(N::CAMERA::GET_FINAL_RENDERED_CAM_ROT, 2);
                fx = -std::sin(rot.z); fy = std::cos(rot.z); flen = 1.0f;
                how = "camera rotation";
            }
            fx /= flen; fy /= flen;
            // Direction to the source from your character (the listener).
            float vx = src_pos.x - me.x, vy = src_pos.y - me.y;
            const float len = std::sqrt(vx * vx + vy * vy);
            float behind = 0.0f;
            if (len > 0.3f) {
                vx /= len; vy /= len;
                sp.pan = (vx * fy - vy * fx) * std::clamp(len / 1.0f, 0.0f, 1.0f);   // right = (fy, -fx)
                behind = std::max(0.0f, -(vx * fx + vy * fy));
            }
            sp.active = true;
            sp.point = std::clamp(0.7f + d / 4.0f, 0.0f, 1.0f);
            sp.device = car ? 0.4f : 1.0f;
            sp.muffle = std::min(1.0f, (car ? std::clamp(g_cfg.car_muffle, 0.0f, 1.0f) : 0.0f) + 0.25f * behind +
                                           0.25f * std::min(1.0f, d / range) + ((!car && in_vehicle) ? 0.4f : 0.0f));
            sp.room = d / (d + 4.0f);
            if ((g_spatial_log -= dt) <= 0.0) {
                g_spatial_log = 3.0;
                logf("custom-radio: 3D %s %.1f m: volume %.2f, pan %+.2f, behind %.2f, muffle %.2f, room %.2f (facing %.2f %.2f from %s)",
                     car ? "car" : "radio", d, gain, sp.pan, behind, sp.muffle, sp.room, fx, fy, how);
            }
        }
    }
    g_engine.set_spatial(sp);

    if (src_kind != g_outside_kind) {
        g_outside_kind = src_kind;
        g_spatial_log = 0.0;
        logf("custom-radio: %s", src_kind == 1 ? "out of the car, Custom keeps playing from it"
                                 : src_kind == 2 ? "Custom plays from a radio near you"
                                                 : "back to normal playback");
    }
    g_outside_last = outside;
    g_engine.set_gain(gain);
    // Scope a custom volume adjustment to the actual car, including when
    // Spotify is playing from it on foot. Other sources use the original path.
    static fm::CarLevels car_levels;
    const auto car_key = [&]() -> fm::CarLevels::Key {
        if (!g_cfg.spotify_car_memory || !car_music || g_engine.station_index() != g_spotify_station)
            return {};
        const auto h = in_vehicle && selected ? veh :
                       src_kind == 1 ? g_custom_veh : vise::NativeHandle{};
        return {h.lo, h.hi};
    };
    const auto adjust_level = [&](bool custom, int delta) {
        const auto key = car_key();
        if (custom && key.valid() && g_engine.volume() > 0) {
            const int changed = car_levels.adjust(key, g_engine.volume(), delta);
            logf("auto-radio: car Spotify volume %d", changed);
            return changed;
        }
        return volume_saves.adjust(custom, delta, g_vol_ms);
    };

    // Wheel source feedback belongs to this menu, not the following drive.
    // Separate player notifications (e.g. added links) retain their own timer.
    static uint64_t menu_source_ms=0;
    if(!menu_open && !session.visible && menu_source_ms && menu_source_ms==g_source_ms)g_source_ms=0;
    // Controls never depend on whether any HUD elements are enabled.
    if (g_cfg.wheel_mode) {
        // Ignore extra bumpers to avoid matching a longer shortcut.
        const WORD shoulders = XINPUT_GAMEPAD_LEFT_SHOULDER | XINPUT_GAMEPAD_RIGHT_SHOULDER;
        auto held = [&](WORD c) {
            return c && !(playback_gate.blocked & c) && (g_pad_now & c) == c && (g_pad_now & shoulders & ~c) == 0;
        };
        const bool wheel_controls = g_cfg.wheel_volume && menu_open;
        const bool up = wheel_controls && held(g_cfg.pad_wheel_vol_up);
        const bool down = wheel_controls && held(g_cfg.pad_wheel_vol_down);
        if (!menu_open && !session.visible) g_vol_ms = 0;   // the volume bar goes with the wheel
        // Next source on Custom: ignore extra bumpers here too.
        const bool wheel_next_source = pad_combo(g_cfg.pad_wheel_source) &&
            (g_pad_now & shoulders & ~g_cfg.pad_wheel_source) == 0 && !hold_shared(g_cfg.pad_wheel_source);
        // Held next / previous source arrive from WheelHolds, already limited to the open Custom wheel.
        // Held next / previous source already passed the open-wheel check (WheelHolds); a gap in the
        // on-foot wheel signal on the frame the hold completes must not drop it.
        const bool held_source = held_on_wheel.next_source || held_on_wheel.prev_source;
        const fm::SourceOf source = fm::wheel_source(g_ctl, cur_engine().visible_count(), wheel_next_source, held_source,
                                                     wheel_open, speaker_input, g_custom_live, g_engine.visible_count());
        if (source == fm::SourceOf::station) {   // a group of yours: its sources
            switch_group_source(!(held_on_wheel.prev_source && !held_on_wheel.next_source && !wheel_next_source));
            menu_source_ms = g_source_ms;
        } else if (source == fm::SourceOf::custom) {
            if (held_on_wheel.prev_source && !held_on_wheel.next_source && !wheel_next_source) g_engine.prev_station();
            else g_engine.next_station();
            resume_after_pause("switched source");
            announce();
            remember_source();
            g_engine.request_media();
            menu_source_ms = g_source_ms = GetTickCount64();
            if (g_cfg.now_playing) g_np.source_switched(-1, g_engine.now_playing_seq(), g_source_ms);
        }
        const int dir = up == down ? 0 : (up ? 1 : -1);
        bool step_now = false;
        if (dir != g_vol_dir) { g_vol_dir = dir; step_now = dir != 0; g_vol_repeat = 0.45; }
        else if (dir != 0 && (g_vol_repeat -= dt) <= 0.0) { step_now = true; g_vol_repeat = 0.12; }
        if (step_now) {
            const int d = dir * std::clamp(g_cfg.volume_step,1,fm::menu::max_wheel_volume_step);
            g_vol_ms = GetTickCount64();
            g_vol_shown = adjust_level(our_live() || speaker_input,d);
        }
    }
    // Volume keys work with the wheel open or closed. They changed the volume without showing
    // anything, which looked like they did nothing: show the wheel's volume bar when the wheel
    // is open, or a short note otherwise.
    if (k_up != k_down) {
        g_vol_ms = GetTickCount64();
        g_vol_shown = adjust_level(true, k_up ? 5 : -5);
        if (!session.visible)
            note((x_here() && g_cur_x >= 0 ? g_extras[g_cur_x].name : std::string("Custom Radio")) + " volume " +
                 std::to_string(g_vol_shown) + "%");
    }
    if (g_song_state == 0 && g_cfg.wheel_mode &&
        (g_cfg.lyrics || g_cfg.song_bar || g_cfg.wheel_volume || g_cfg.show_controls || g_cfg.now_playing)) {
        fm::overlay_start(&logf);
        g_song_state = 1;
    }
    if (g_song_state == 1) {
        const bool wheel_visible = session.visible && in_vehicle;
        const bool speaker = session.visible && !in_vehicle;
        const fm::NowPlaying np = cur_engine().now_playing();
        bool show = g_cfg.song_bar && our_live() && wheel_visible;
        // A speaker's menu showing Custom's song: the bar goes under its lines (own position).
        if (speaker && g_cfg.song_bar) show = true;
        if (show != g_bar_show_last) {
            g_bar_show_last = show;
            logf("bar: %s", show ? "shown" : "hidden");
        }
        fm::OverlayState o;
        if(session.visible)o.wheel_fade=session.fade;
        o.show = show;
        // The trigger prompts beside the seek bar are controller prompts: not for keyboard players.
        o.seek_prompts = show && (speaker || our_live()) && legend_device() != 1;
        o.pos_s = np.pos_s;
        o.len_s = np.len_s;
        o.x = speaker ? g_cfg.speaker_bar_x : g_cfg.bar_x;
        o.y = speaker ? g_cfg.speaker_bar_y : g_cfg.bar_y;
        o.w = g_cfg.bar_w;
        o.h = g_cfg.bar_h;
        o.text_size = g_cfg.bar_text;
        o.vol = g_vol_shown;
        o.vol_ms = session.visible ? g_vol_ms : 0;
        o.vol_hold_s = g_cfg.vol_bar_seconds;
        o.vol_h = g_cfg.vol_bar_height;
        // A note (e.g. a YouTube link being added) or the source just switched to, whichever is newer.
        if (g_note_ms > g_source_ms) o.source = g_note;
        else if (const int m = x_here() ? group_member(g_cur_x) : -1; m >= 0) o.source = "Source: " + g_extras[g_cur_x].members[m].name;
        else o.source = "Source: " + narrow(cur_engine().station_name(cur_engine().station_index()));
        o.xbox_names = xbox_names();
        o.game_w = g_game_w;
        o.game_h = g_game_h;
        o.wheel_open = g_cfg.show_controls && input && (wheel_visible || speaker);
        if (o.wheel_open) {
            o.controls = controls_list(our_live(),speaker,cur_engine().visible_count());
            o.controls_title = (our_live() || speaker) ? "CUSTOM RADIO CONTROLS" : "RADIO CONTROLS";
        }
        o.source_ms = std::max(g_source_ms, g_note_ms);
        o.wheel_source=o.source_ms && o.source_ms==menu_source_ms;
        if(o.wheel_source && !session.visible)o.source_ms=0;
        // "Now playing" card: the song after a skip, a switch or the radio coming on (each engine counts its own songs).
        if (const char* why = g_np.tick(g_ctl, {GetTickCount64(), cur_engine().now_playing_seq(), g_custom_live,
                                                g_last_station_hash == fm::kCustomHash, g_cfg.now_playing,
                                                g_cfg.now_playing_seconds}, [] {
                const fm::NowPlaying s = cur_engine().now_playing();
                return s.title.empty() ? fm::CardSong{np_cut(s.text), {}} : fm::CardSong{np_cut(s.title), np_cut(s.artist)};
            }))
            logf("card: [%s] %s%s%s (%s)", g_cur_x >= 0 ? g_extras[g_cur_x].name.c_str() : "Custom", g_np.title.c_str(),
                 g_np.artist.empty() ? "" : " - ", g_np.artist.c_str(), why);
        o.np_title = g_np.title;
        o.np_artist = g_np.artist;
        o.np_ms = g_cfg.now_playing ? g_np.card_ms : 0;
        if (car_music && g_custom_live && !same_car) {
            const fm::Ms before = g_np.card_ms;
            g_np.show({np_cut(np.title.empty() ? np.text : np.title), np_cut(np.artist)}, -1, GetTickCount64());
            g_np.card_seq = cur_engine().now_playing_seq();
            if (!g_cfg.now_playing) g_np.card_ms = before;
            o.np_title = g_np.title;
            o.np_artist = g_np.artist;
            if (g_cfg.now_playing) o.np_ms = g_np.card_ms;
        }
        o.np_hold_s = g_cfg.now_playing_seconds;
        o.np_x = g_cfg.now_playing_x;
        o.np_y = g_cfg.now_playing_y;
        // Cover art: the song's picture for the "Now playing" card (a cover picture next to the file, the
        // file's own cover art, or the streaming app's picture). Loaded once per song by the worker.
        if (g_cfg.cover_art && (g_custom_live || x_here()) && !np.title.empty()) {
            std::wstring file = np.file;
            std::string key;
            // One of your stations: its logo for a song without a picture (in a group, the logo of the station playing).
            std::wstring fallback;
            if (x_here() && g_cur_x >= 0 && g_cur_x < (int)g_extras.size()) {
                const ExtraStation& xs = g_extras[g_cur_x];
                if (const int m = group_member(g_cur_x); m >= 0) fallback = xs.members[m].logo;
                if (fallback.empty()) fallback = xs.logo;
            }
            if (!file.empty()) key = "f:" + narrow(file);
            else key = "m:" + np.title + '\x1f' + np.artist + '\x1f' +
                       (np.art ? std::to_string(reinterpret_cast<size_t>(np.art.get())) : "-");
            const std::string what = np.artist.empty() ? np.title : np.artist + " - " + np.title;
            if (!fallback.empty()) key += "\x1f" + narrow(fallback);
            o.np_cover = g_cover.tick(key, file, np.art, what, fallback);
        }
        // The same picture on the wheel, over the logo of the station that plays.
        fm::logo_cover(o.np_cover, x_here() ? g_cur_x + 1 : 0);
        // A card can start later in this tick than the wheel sample.
        // Track the real session even with Show Controls disabled, including
        // the exit animation, so no radar is inserted under a fading legend.
        const auto frame=GetTickCount64();
        const bool card=o.np_ms && !o.np_title.empty() &&
            (frame<=o.np_ms || frame-o.np_ms<(o.np_hold_s+.5f)*1000.f);
        static fm::hud::CornerTracker corners;
        const auto context=corners.update(frame,in_vehicle,same_car,menu_open || session.visible,card?o.np_ms:0);
        if(o.wheel_open || card)o.corners=visible_corners(frame,context);
        const uint32_t c = g_cfg.bar_color;
        o.fill[0] = (uint8_t)(c >> 24); o.fill[1] = (uint8_t)(c >> 16);
        o.fill[2] = (uint8_t)(c >> 8);  o.fill[3] = (uint8_t)c;
        // Lyrics: the current synced line for the song playing on Custom (any of its sources).
        if (g_cfg.lyrics) {
            const std::string lt = np.title.empty() ? np.text : np.title;
            const std::string la = np.title.empty() ? std::string() : np.artist;
            std::string line;
            if (g_custom_live && !lt.empty()) {
                const double pos = np.pos_s - (double)g_cfg.lyrics_offset_ms / 1000.0;
                line = utf8_cut(g_lyrics.tick(lt, la, np.len_s, pos), g_cfg.lyrics_max_chars);
                if (!line.empty() && g_cfg.lyrics_track) {
                    const std::string tt = utf8_cut(lt, g_cfg.lyrics_title_chars);
                    const std::string aa = utf8_cut(la, g_cfg.lyrics_artist_chars);
                    std::string prefix;
                    if (!tt.empty() && !aa.empty()) prefix = tt + "|" + aa + ": ";
                    else if (!tt.empty()) prefix = tt + ": ";
                    else if (!aa.empty()) prefix = aa + ": ";
                    line = prefix + line;
                }
            }
            o.lyric_show = g_custom_live && !line.empty();
            o.lyric_text = line;
            o.lyric_x = g_cfg.lyrics_x;
            o.lyric_y = g_cfg.lyrics_y;
            o.lyric_size = g_cfg.lyrics_size;
            o.lyric_shadow = g_cfg.lyrics_shadow;
            o.lyric_italic = g_cfg.lyrics_italic;
            o.lyric_weight = g_cfg.lyrics_weight;
            o.lyric_note = g_cfg.lyrics_note;
            o.lyric_font = g_cfg.lyrics_font;
            const uint32_t lc = g_cfg.lyrics_color, lb = g_cfg.lyrics_bg;
            o.lyric_color[0] = (uint8_t)(lc >> 24); o.lyric_color[1] = (uint8_t)(lc >> 16);
            o.lyric_color[2] = (uint8_t)(lc >> 8);  o.lyric_color[3] = (uint8_t)lc;
            o.lyric_bg[0] = (uint8_t)(lb >> 24); o.lyric_bg[1] = (uint8_t)(lb >> 16);
            o.lyric_bg[2] = (uint8_t)(lb >> 8);  o.lyric_bg[3] = (uint8_t)lb;
        }
        fm::overlay_update(o);
    }
    // Game sound: the music goes to the game, and plays whenever the game plays Custom near you.
    if (g_game_sound) {
        g_engine.set_game_feed(true);
        const bool in_break = ad_break_tick(inv, dt);   // #106: real adverts and news between your songs, on the native station
        // Custom: songs only, no DJ or ads (the copied station has its own). Repeated in case the game resets it.
        if (!in_break && (g_music_only_timer -= dt) <= 0.0) {
            g_music_only_timer = 5.0;
            inv.call<void>(N::AUDIO::_SET_RADIO_STATION_MUSIC_ONLY, fm::kCustomHash, true);
            for (const auto& s : g_extras) inv.call<void>(N::AUDIO::_SET_RADIO_STATION_MUSIC_ONLY, s.hash, true);
            static bool s_logged = false;
            if (!s_logged) { s_logged = true; logf("game-sound: Custom set to songs only (no ads or talk segments)"); }
        }
    }
    // The music only runs for a radio that really is on Custom: the car you're in (selected), the car you just
    // left with its radio on, or a speaker near you. The sound alone is not proof of it.
    bool left_car = false;
    if (g_game_sound && g_cfg.wheel_mode) {
        static vise::NativeHandle s_left{};
        static double s_grace = 0.0;
        // The Spotify exit gesture above owns its range. Do not let the
        // generic 40 m tail restart this source after the selected cutoff.
        if (spotify_car) { s_left = {}; s_grace = 0.0; }
        else if (in_vehicle) {
            // The radio's on-flag can go off while you are still climbing out: only another station / car forgets it.
            if (g_custom_live) { s_left = veh; s_grace = 1.0; }
            else if (!same(s_left, veh) || (g_last_station_hash != 0 && g_last_station_hash != fm::kCustomHash)) s_left = {};
        } else if (s_left.valid() && ped.valid()) {
            const bool exists = inv.call<bool>(N::ENTITY::DOES_ENTITY_EXIST, s_left);
            const bool on = exists && inv.call<bool>(N::AUDIO::_GET_ENTITY_RADIO_IS_ON, s_left);
            if (on && (inv.call<uint32_t>(N::AUDIO::_GET_ENTITY_RADIO_STATION, s_left) == fm::kCustomHash ||
                       inv.call<uint32_t>(N::AUDIO::_GET_ENTITY_TUNED_RADIO_STATION, s_left) == fm::kCustomHash)) s_grace = 1.0;
            else s_grace -= dt;
            if (s_grace <= 0.0) s_left = {};
            else left_car = dist(me, inv.call<vise::Vec3>(N::ENTITY::GET_ENTITY_COORDS, s_left, true)) <= kSpeakerHearing;
        }
    }
    // With the world mix on, cars and places can play Custom too (not every one is a radio object the scan
    // sees), so Custom's song heard nearby keeps counting there. With it off, only your own radios do (#53).
    const bool world_mix_on = g_cfg.world_genre != "none" && (g_cfg.world_genre != "any" ||
        g_cfg.world_share > 0 || g_cfg.car_share > 0 || g_cfg.place_share > 0);
    const bool heard = g_game_sound && !in_vehicle &&
        (g_custom_speaker_near || (!spotify_car && (left_car || world_mix_on) && fm::game_audio_custom_heard(1500)));
    // One VISE call-screen sample feeds the transport and the volume envelope.
    // Choose again on a source switch, even when a call is already in progress.
    const bool spotify_source = g_spotify_station >= 0 && g_engine.station_index() == g_spotify_station;
    const bool enhanced = spotify_source && g_cfg.wheel_mode;
    const auto route = fm::SpotifyRoute::choose(enhanced, g_game_sound, in_vehicle, selected,
        g_radio_on_last == 1 && g_last_station_hash == fm::kCustomHash,
        src_kind == 1, parked_custom, g_engine.spotify_fallback(), follow_power);
    // Publish the route after the physical speaker levels below.
    const bool direct_output = !follow_power && (!g_game_sound || route.local_audio());
    static auto last_route = fm::SpotifyRoute::idle;
    const auto audible_route = (selected && in_vehicle) || outside || heard ? route.kind : fm::SpotifyRoute::idle;
    if (last_route != audible_route) {
        last_route = audible_route;
        logf("custom-radio: Spotify route %s",
             audible_route == fm::SpotifyRoute::idle ? "idle" : route.label());
    }
    static fm::RadioCallReader phone;
    static fm::CallPlayback calls;
    const bool previous_call = calls.connected;
    // VISE reads the call screen's "on a call" flag only while that screen registers or updates; when the game keeps
    // the screen after a call, the flag stays on (seen: "connected" for 8+ minutes, every station held, music never
    // came back). So a call counts only while the phone is in use (the phone task or the phone itself), or for its
    // first 20 s (a call with no phone in hand).
    static uint64_t s_call_since = 0;
    static bool s_said_stale = false;
    calls.update(dt, enhanced, [&] {
        const bool flag = phone.connected(now);
        if (!flag) { s_call_since = 0; s_said_stale = false; return false; }
        if (!s_call_since) s_call_since = now;
        const bool in_use = inv.try_call<bool>(N::PED::IS_PED_RUNNING_MOBILE_PHONE_TASK, ped).value_or(false) ||
                            inv.try_call<bool>(N::MOBILE::_IS_PED_MOBILE_PHONE_ACTIVE, ped).value_or(false);
        if (in_use || now - s_call_since < 20000) return true;
        if (!s_said_stale) {
            s_said_stale = true;
            logf("custom-radio: phone call: VISE still says a call is on, but the phone isn't in use: treated as over");
        }
        return false;
    });
    if (previous_call != calls.connected)
        logf("custom-radio: phone call %s", calls.connected ?
            (enhanced ? "connected (Spotify level)" : "connected (Custom pause)") : "ended");
    const bool running = calls.running(g_user_paused || (g_ad_hold && g_break_station == 0), g_game_paused, focused,
                                       g_cfg.pause_unfocused);
    fm::game_feed_set_held(!calls.running(g_user_paused, false, focused, g_cfg.pause_unfocused), 0);
    const bool active = ((selected && in_vehicle) || outside || heard) && running;
    // The stock station can power on late. Preserve the slider for manual switches.
    const bool block_stock = fm::RadioPriority::block_stock(
        g_cfg.mute_game_radio && g_cfg.wheel_mode && direct_output,
        in_vehicle, selected, spotify_source, g_last_station_hash, fm::kCustomHash);
    const int radio_level = fm::RadioPriority::level(block_stock, g_game_vol);
    if (radio_level >= 0 && radio_level != g_game_vol_applied) {
        fm::radio_volume_set(radio_level / 100.0f);
        g_game_vol_applied = radio_level;
    }
    static bool guarding = false;
    if (guarding != block_stock) {
        guarding = block_stock;
        logf("auto-radio: stock station guard %s", guarding ? "on" : "off");
    }

    static fm::SpotifyDialogue dialogue;
    static fm::DialogueFilter filter;
    static fm::CabinDoors doors;
    static const char* reason = "idle";
    const bool follow_dialogue = active && enhanced &&
        (g_cfg.spotify_dialogue_volume < 100 || g_cfg.spotify_call_volume < 100 ||
         g_cfg.spotify_cutscene_volume < 100);
    if (!follow_dialogue) filter = {};
    const bool previously_low = dialogue.low();
    const auto old_request = dialogue.requested;
    const float speech_gain = dialogue.mix(follow_dialogue, dt, [&] {
        const auto voice = filter.update(now, fm::read_story_voice(inv, ped, calls.connected));
        const bool call = voice == fm::Voice::call;
        const bool scene = !call && vise::game::AnimScene(inv).is_cutscene_playing();
        reason = scene ? "cutscene" : fm::DialogueFilter::label(voice);
        return fm::SpotifyDialogue::choose(call, scene, voice != fm::Voice::none,
                                           g_cfg.spotify_call_volume, g_cfg.spotify_cutscene_volume,
                                           g_cfg.spotify_dialogue_volume);
    }, {g_cfg.spotify_fade_ms, g_cfg.spotify_hold_ms, g_cfg.spotify_recovery_ms});
    if (dialogue.requested >= 0 && dialogue.requested < 100 &&
        (!previously_low || (old_request >= 0 && old_request != dialogue.requested))) {
        logf("custom-radio: Spotify dialogue lowering volume (%s, %d%%)", reason, dialogue.requested);
    } else if (previously_low && !dialogue.low()) {
        logf("custom-radio: Spotify dialogue normal volume");
    }
    const auto key = car_key();
    g_engine.set_spotify_car_offset(car_levels.offset(key));
    const auto parked = (active && spotify_source && !follow_power && !in_vehicle && src_kind == 1)
                      ? fm::CarLevels::Key{g_custom_veh.lo,g_custom_veh.hi} : fm::CarLevels::Key{};
    const float cabin_gain = doors.tick(parked, now, dt, g_cfg.spotify_door_muffle, [&] {
        return fm::widest_cabin_door(inv, g_custom_veh);
    });
    g_engine.set_spotify_dialogue_gain(speech_gain * cabin_gain);
    // Publish even during native playback, before the route can change. The
    // first local block must never see the in-car unity gain on power loss.
    const auto exterior = fm::SpotifySpeakerLevel::outside(src_kind==1, g_cfg.outside_volume,
        g_cfg.spotify_door_muffle, local_distance, cabin_gain, speech_gain);
    // Undo only positive game-only boost for the short pre-ignition speaker.
    // This runs on the game thread. Only convert dB after a settings change.
    static float last_boost = -1.f, cabin_trim = 1.f;
    const float boost = std::clamp(g_cfg.music_boost, 0.f, 18.f);
    if (boost != last_boost) {
        cabin_trim = std::pow(10.f, -boost / 20.f);
        last_boost = boost;
    }
    const float speaker = seat_only && in_vehicle ? cabin_trim * speech_gain :
                          (!in_vehicle && finished_car.valid() && !outside ? 0.f : exterior);
    g_engine.set_spotify_speaker(speaker, enhanced && selected && in_vehicle && !fadingExit,
                                 cabin_trim * speech_gain);
    g_engine.set_spotify_direct(route.force_direct());
    g_engine.set_clock_running(running);
    // Custom tuned near you (your car, or a speaker), whether playing or paused.
    // (A speaker or car radio on Custom within 40 m counts too, before its song is recognized.)
    g_custom_here = (selected && in_vehicle) || outside || left_car || heard || (g_game_sound && g_custom_speaker_near);
    // A source switch is handled at its button above. A user can also
    // tune Custom with the game controls or explicitly resume playback.
    const bool tuned = same_car && g_custom_live && !was_custom &&
        ((!restoring && prior_station && prior_station != 0xFFFFFFFFu &&
          (prior_station != g_last_station_hash || radio_was_off)) || wheel_open || g_cfg.radio_off_mode);
    // Tuning Custom is game state, not a key edge: the input gate must not drop it.
    // Latch it so a tick where the request cannot be made yet does not lose the edge.
    static bool s_tuned_request = false;
    if (!g_custom_live) s_tuned_request = false;
    if (tuned || (music.active && !same_car && (!follow_power || selected))) s_tuned_request = true;
    if (s_tuned_request && !g_user_paused && request_selected_player(true)) s_tuned_request = false;
    // Custom tuned here and not paused means the player is wanted, however it got
    // tuned. State, not an edge: a dropped key press or a late station change cannot lose it.
    const bool wanted = g_custom_here && !g_user_paused && !restoring &&
                        !g_engine.media_requested(g_engine.station_index());
    request_selected_player(wanted || (input && ((k_toggle && g_custom_on) ||
        (k_pause && custom_selected_prev && !g_user_paused))));
    // Keep a native session quiet over a menu pause. The media helper can
    // return it to the desktop on a real departure or an explicit user pause.
    g_engine.set_spotify_native_selected(audible_route == fm::SpotifyRoute::native &&
        !g_user_paused && (focused || !g_cfg.pause_unfocused));
    if (active != g_active) {
        g_active = active;
        logf("custom-radio: music %s (car %d, left car %d, speaker %d, paused %d)", active ? "runs" : "stops",
             selected && in_vehicle ? 1 : 0, left_car ? 1 : 0, g_custom_speaker_near ? 1 : 0, g_game_paused ? 1 : 0);
        if (!active && selected && in_vehicle)
            logf("custom-radio: playback held by %s", g_user_paused ? "manual pause" :
                 g_game_paused ? "game menu" : !focused && g_cfg.pause_unfocused ? "window focus" : "call");
        g_engine.set_playing(active);
    }
    // A station of your own's music runs while the game plays it near you.
    {
        const bool clock_ok = !g_user_paused && !g_game_paused && !calls.connected && (focused || !g_cfg.pause_unfocused);   // a call pauses them too
        static bool s_run[fm::kMaxExtraStations] = {};
        for (size_t i = 0; i < g_extras.size(); ++i) {
            const auto& e = g_xeng[i];
            if (!e) continue;
            // A streaming app keeps playing through a short visit to another station (4 s): pausing and playing it
            // again at once is where it could end up paused.
            // Not when you tuned your car to another station: the app is paused at once then (it played on for 4 s).
            const bool elsewhere = our_live() && (g_cur_x >= 0 ? g_cur_x : -1) != int(i);
            // The station in your car keeps running through a short gap of the game's (a voice that ends and the
            // next that starts): pausing it there and starting it again made the cut longer.
            const bool tuned_here = our_live() && g_cur_x == int(i);
            const unsigned grace = tuned_here ? 12000u : e->media_source(e->station_index()) && !elsewhere ? 4000u : 1500u;
            const bool held = g_ad_hold && g_break_station == int(i) + 1;   // an ad break on it (#106)
            const bool run = g_game_sound && fm::game_audio_custom_heard(grace, int(i) + 1) && clock_ok && !held;
            fm::game_feed_set_held(!clock_ok, int(i) + 1);   // paused: its voices get nothing (no snippets in a call)
            e->set_clock_running(clock_ok);
            if (run != s_run[i]) {
                s_run[i] = run;
                logf("custom-radio: your station %s: music %s", g_extras[i].name.c_str(), run ? "runs" : "stops");
                e->set_playing(run);
            }
        }
    }
    // The station tuned in your car keeps the streaming apps while it plays one of them (Media app, Spotify, ...):
    // switching Custom's source to an app takes them over, and a station you just left can't take them back.
    {
        int pin = -1, tuned = -1;
        if (our_live()) {
            fm::RadioEngine& e = cur_engine();
            tuned = g_cur_x >= 0 ? g_cur_x + 1 : 0;
            if (e.media_source(e.station_index())) pin = tuned;
        }
        static int s_tuned = -2;
        if (tuned != s_tuned) {
            s_tuned = tuned;
            fm::engine_set_tuned_feed(tuned);
        }
        static int s_pin = -2;
        if (pin != s_pin) {
            s_pin = pin;
            fm::engine_pin_media_owner(pin);
        }
    }
    // Publish the tick only once the new play/pause state is visible.
    g_engine.heartbeat();

    // Keep the car's own radio silent while Custom plays (hotkey mode).
    const auto muteCar = in_vehicle ? veh : g_custom_veh;
    // ... and while a break is looked for (#106): a bit of each item passed by would be heard.
    const bool want_mute = (our_live() && g_break_quiet > 0.0) ||
        (direct_output && !g_cfg.radio_off_mode && g_cfg.mute_game_radio &&
         ((selected && in_vehicle) || (virtualCar && src_kind == 1)));
    if (g_muted_veh.valid() && (!want_mute || !same(g_muted_veh, muteCar))) {
        if (inv.call<bool>(N::ENTITY::DOES_ENTITY_EXIST, g_muted_veh))
            set_vehicle_radio_volume(inv, g_muted_veh, 1.0f);
        g_muted_veh = {};
    }
    // Game stations: their own volume on top of the Media slider (see radio_volume_hook.cpp). With game sound, Custom
    // and your stations play through the game's radio sound too, so the built-in volume would lower them as well
    // (their own volume is already in the music): while one of them plays in your car, the built-in volume is left out.
    {
        const int want = g_game_vol < 0 ? -1 : (g_game_sound && our_live()) ? 100 : g_game_vol;
        if (want >= 0 && want != g_game_vol_applied) {
            fm::radio_volume_set(want / 100.0f);
            g_game_vol_applied = want;
        }
    }
    {
        int sl[6];
        static int last[6] = {-1, -1, -1, -1, -1, -1};
        if (fm::radio_volume_sliders(sl) && memcmp(sl, last, sizeof sl) != 0) {
            memcpy(last, sl, sizeof sl);
            logf("radiovol: game volume sliders %d %d %d %d %d %d", sl[0], sl[1], sl[2], sl[3], sl[4], sl[5]);
        }
    }
    if (want_mute) {
        g_mute_timer -= dt;
        if (!same(g_muted_veh, muteCar) || g_mute_timer <= 0.0 ||
            fm::RadioPriority::refresh_mute(in_vehicle, prior_station, g_last_station_hash, radio_was_off, g_radio_on_last == 1)) {
            set_vehicle_radio_volume(inv, muteCar, 0.0f);
            g_muted_veh = muteCar;
            g_mute_timer = 1.0;   // re-apply every second in case the game resets it
        }
    }
}

enum class LogoChoice { station, bundled, personal };

LogoChoice choose_logo(const Config& cfg, const std::wstring& file)
{
    if (!cfg.wheel_mode || cfg.custom_logo.empty()) return LogoChoice::station;
    const auto attr = GetFileAttributesW(file.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY))
        return LogoChoice::personal;
    // Also cover existing profiles with the former default slot (0). Respect
    // explicitly numbered game icons and custom filenames that are missing.
    if ((cfg.station_icon == -1 || cfg.station_icon == 0) && upper(cfg.custom_logo) == "LOGO.PNG")
        return LogoChoice::bundled;
    return LogoChoice::station;
}

std::wstring module_dir()
{
    HMODULE self = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&module_dir), &self);
    wchar_t buf[MAX_PATH * 2] = {};
    GetModuleFileNameW(self, buf, (DWORD)std::size(buf));
    std::wstring p = buf;
    const size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? L"." : p.substr(0, s);
}

// A runner with an integrated script host keeps its profile outside the
// plugins subdirectory. Never start a second radio alongside its linked copy.
static bool integrated_radio_off(const std::string& ini){
    bool off=false;
    for_each_line(ini,[&](const std::string& line){
        const auto eq=line.find('=');
        if(eq==std::string::npos || trim(line.substr(0,eq))!="radio.custom")return;
        const auto val=upper(trim(line.substr(eq+1)));
        if(val=="0" || val=="OFF" || val=="FALSE")off=true;
    });
    return off;
}
// Match the installer's Get-RadioLayout before opening or migrating a profile.
enum class RadioHost { standalone, integrated, incomplete };
static bool frontier_build(const std::wstring& file){
    FILE* f=_wfopen(file.c_str(),L"rb");
    if(!f)return false;
    char line[1024];
    bool match=false;
    for(int n=0;n<2 && fgets(line,sizeof line,f);++n){
        std::string s=line;
        if(s.starts_with("\xef\xbb\xbf"))s.erase(0,3);
        s=upper(trim(s));
        if(s=="LARP-FRONTIER" || s.starts_with("LARP-FRONTIER ") ||
           s.starts_with("LARP-FRONTIER\t") || s.starts_with("(LARP FRONTIER;")){
            match=true;
            break;
        }
    }
    fclose(f);
    return match;
}
static RadioHost radio_host_layout(const std::wstring& bin){
    const auto host=bin+L"\\script-host";
    const DWORD attrs=GetFileAttributesW(host.c_str());
    if(attrs==INVALID_FILE_ATTRIBUTES){
        const DWORD error=GetLastError();
        if(error!=ERROR_FILE_NOT_FOUND && error!=ERROR_PATH_NOT_FOUND)return RadioHost::incomplete;
        if(frontier_build(bin+L"\\..\\BUILD.txt") || frontier_build(bin+L"\\BUILD.txt"))
            return RadioHost::incomplete;
        return RadioHost::standalone;
    }
    auto dir=[](const std::wstring& path){
        const auto a=GetFileAttributesW(path.c_str());
        return a!=INVALID_FILE_ATTRIBUTES && (a&FILE_ATTRIBUTE_DIRECTORY);
    };
    if(!(attrs&FILE_ATTRIBUTE_DIRECTORY) || !dir(host+L"\\profiles") ||
       !dir(host+L"\\gta6-custom-radio"))return RadioHost::incomplete;
    return RadioHost::integrated;
}
} // namespace


#if VISE_ABI_MINOR >= 4
// The ABI 1.1 table is 88 bytes (it ends before is_menu_open); ABI 1.4 starts at 128; the HUD callbacks the
// overlay reaches by offset sit at 152.
static_assert(offsetof(vise_host_api_v1, is_menu_open) == 88);
static_assert(offsetof(vise_host_api_v1, register_script) == 128);
static_assert(offsetof(vise_host_api_v1, register_hud) == 152);
#endif
VISE_PLUGIN_ENTRY(const vise_host_api_v1* host, vise_plugin_info_v1* info)
{
    const vise::Host api(host);
    // Built with the newest VISE SDK, but it still runs on older VISE (ABI 1.1 and up): the newer host
    // functions are only used when the host has them. The SDK's own check would refuse every host older
    // than the SDK, so the plugin checks the ABI 1.1 table it needs itself, and asks for no newer ABI
    // than the host offers.
    constexpr uint32_t kAbi11TableSize = 88;    // vise_host_api_v1 through resolve_native_name (ABI 1.1)
    if (!host) return VISE_ERR_INVALID_ARG;
    if (host->abi_major != VISE_ABI_MAJOR || host->abi_minor < 1 || host->size < kAbi11TableSize)
        return VISE_ERR_ABI_MISMATCH;
    if (const auto status = vise::fill_info(info, "gta6-custom-radio", "2.0.1", "based on GTA6-FM by mastersword64"); status != VISE_OK)
        return status;
    if (info->abi_minor > host->abi_minor) info->abi_minor = host->abi_minor;
    const std::wstring mdir = module_dir();
    wchar_t exe[4096]{};
    const auto n=GetModuleFileNameW(nullptr,exe,DWORD(std::size(exe)));
    if(!n || n>=std::size(exe))return VISE_OK;
    const std::wstring executable(exe,n);
    const auto bin=executable.substr(0,executable.find_last_of(L"\\/"));
    auto data_root=mdir;
    const auto layout=radio_host_layout(bin);
    if(layout==RadioHost::incomplete){
        api.log(VISE_LOG_WARN,"Custom Radio idle: incomplete Frontier script host. Repair the runner before using the radio.");
        return VISE_OK;
    }
    if(layout==RadioHost::integrated){
        const auto root=bin.substr(0,bin.find_last_of(L"\\/"));
        auto path=WheelBindings::env(L"BBC_MODS_INI");
        if(path.empty())path=root+L"\\mods.ini";
        std::string ini;
        const auto host_path=bin+L"\\script-host";
        if(_wcsicmp(mdir.c_str(),(host_path+L"\\plugins").c_str()) ||
           !read_text(path,ini) || !integrated_radio_off(ini) || !WheelBindings::env(L"GTA6CR_HOME").empty()){
            api.log(VISE_LOG_WARN,"Custom Radio idle: integrated host requires its plugins folder and built-in radio off.");
            return VISE_OK;
        }
        data_root=host_path;
    }
    g_host = api;
    const std::wstring dir = data_root + L"\\gta6-custom-radio";
    g_dir = dir;
    // An older install (GTA6-FM for VISE) used plugins\\gta6-fm: take its settings and music over.
    const std::wstring old_dir = mdir + L"\\gta6-fm";
    bool migrated = false;
    if (data_root == mdir && GetFileAttributesW(dir.c_str()) == INVALID_FILE_ATTRIBUTES &&
        (GetFileAttributesW(old_dir.c_str()) & FILE_ATTRIBUTE_DIRECTORY) &&
        GetFileAttributesW(old_dir.c_str()) != INVALID_FILE_ATTRIBUTES)
        migrated = MoveFileW(old_dir.c_str(), dir.c_str()) != 0;
    CreateDirectoryW(dir.c_str(), nullptr);
    CreateDirectoryW((dir + L"\\music").c_str(), nullptr);
    write_text_if_missing(dir + L"\\radio.ini", kDefaultIni);
    add_missing_ini_keys(dir + L"\\radio.ini");
    g_log_file = start_radio_log(dir);
    logf("custom-radio: session started");

    if (migrated) logf("custom-radio: moved your settings and music from plugins\\gta6-fm to plugins\\gta6-custom-radio");
    // The old plugin file must not run at the same time (both would hook the same game functions).
    if (GetFileAttributesW((mdir + L"\\gta6-fm.asi").c_str()) != INVALID_FILE_ATTRIBUTES) {
        logf("custom-radio: the old plugins\\gta6-fm.asi is still installed. Delete it and restart; "
             "GTA6 Custom Radio stays off until then.");
        flush_log_to_host();
        return VISE_OK;
    }
    g_cfg = load_config(dir + L"\\radio.ini");
    // Only launch from the normal plugin directory on the supported runner.
    if (g_cfg.wheel_mode && g_cfg.game_sound && g_cfg.soloist_prepare_early &&
        g_cfg.spotify && g_cfg.spotify_player != "browser" &&
        data_root == mdir && !_wcsicmp(executable.c_str(),(bin+L"\\vodka.exe").c_str()) &&
        !_wcsicmp(mdir.c_str(),(bin+L"\\plugins").c_str()))
        start_soloist_worker(dir,mdir);
    logf("custom-radio: Spotify levels (call %d, dialogue %d, cutscene %d)",
         g_cfg.spotify_call_volume, g_cfg.spotify_dialogue_volume, g_cfg.spotify_cutscene_volume);
    logf("custom-radio: parked Spotify early fade, range %.1f m, outside %.0f%%", g_cfg.outside_range, 100.f * g_cfg.outside_volume);
    volume_saves={};
    setup_radio_menu();
    fm::wheel_set_icon_slot(g_cfg.station_icon);
    // Game sound: Custom is a native station of the game with your music (real_station.cpp). Without it, the
    // copied station stays silent and the plugin plays your music itself.
    g_game_sound = g_cfg.wheel_mode && g_cfg.game_sound && hook_game_sound();
    g_game_sound_tries = (g_cfg.wheel_mode && g_cfg.game_sound && !g_game_sound && !fm::real_station_gave_up()) ? 30 : 0;   // retried once a second
    if (g_cfg.wheel_mode && g_cfg.game_sound && !g_game_sound && !g_game_sound_tries)
        logf("game-sound: Custom uses the plugin's own player (the native station is off for this game version)");
    logf("custom-radio: game audio requested %d, attached %d, auto car %d, tap count %d",
        g_cfg.game_sound, g_game_sound, g_cfg.spotify_auto_car, g_cfg.spotify_double_tap ? 2 : 1);
    apply_game_sound();

    std::vector<std::wstring> files;
    scan_music(dir + L"\\music", files);
    std::vector<fm::Station> stations;
    // Multiple stations: Custom always has Local Music (first), even with no songs yet, so every source that becomes a
    // station of its own leaves Custom. Without it Custom kept them all, and a source on both (Spotify on Custom and on
    // its own station) was paused and played by each in turn.
    const bool separate_soon = g_cfg.wheel_mode && g_cfg.game_sound && g_cfg.separate_stations;
    if (!files.empty() || separate_soon) stations.push_back({L"Local Music", ""});
    g_has_local = !stations.empty();
    if (files.empty() && separate_soon)
        logf("custom-radio: no songs in %s\\music yet: Custom plays them as you add them (Multiple stations)", narrow(dir).c_str());
    // hide_uninstalled: a streaming source only appears when its app is installed (Spotify and
    // TIDAL register a URL protocol on install; the known install folders are the fallback).
    const bool spotify_on = g_cfg.spotify && (!g_cfg.hide_uninstalled || fm::streaming_app_installed(1));
    const bool tidal_on = g_cfg.tidal && (!g_cfg.hide_uninstalled || fm::streaming_app_installed(3));
    if (g_cfg.spotify && !spotify_on) logf("custom-radio: Spotify is not installed; its source stays hidden");
    if (g_cfg.tidal && !tidal_on) logf("custom-radio: TIDAL is not installed; its source stays hidden");
    g_spotify_station = -1;
    if (spotify_on) {
        g_spotify_station = (int)stations.size();
        fm::Station sp;
        sp.name = L"Spotify";
        sp.media = 1;
        stations.push_back(std::move(sp));
    }
    g_apple_station = -1;
    if (g_cfg.apple_music) {
        g_apple_station = (int)stations.size();
        fm::Station am;
        am.name = L"Apple Music";
        am.media = 2;
        stations.push_back(std::move(am));
    }
    g_tidal_station = -1;
    if (tidal_on) {
        g_tidal_station = (int)stations.size();
        fm::Station td;
        td.name = L"TIDAL";
        td.media = 3;
        stations.push_back(std::move(td));
    }
    g_media_station = -1;
    if (g_cfg.media_app) {
        g_media_station = (int)stations.size();
        fm::Station ma;
        ma.name = L"Media app";
        ma.media = 4;
        stations.push_back(std::move(ma));
    }
    write_text_if_missing(dir + L"\\youtube.txt", kDefaultYoutube);
    std::vector<std::string> yt_urls;
    std::vector<int> yt_station;
    g_data_dir = dir;
    g_lyrics.start(&logf, dir);
    g_cover.start(&logf);
    g_yt_txt_time = file_time(dir + L"\\youtube.txt");
    const auto startup_source_limit = library_slot_limit();
    for (auto& s : load_youtube(dir + L"\\youtube.txt")) {
        if (stations.size() >= startup_source_limit) break;
        if (s.name.empty()) s.name = widen("YouTube " + std::to_string(yt_urls.size() + 1));
        const auto key=youtube_key(s.url);
        g_yt_known.push_back(key);
        g_yt_station[key] = (int)stations.size();
        yt_station.push_back((int)stations.size());
        yt_urls.push_back(s.url);
        stations.push_back(std::move(s));
    }
    write_text_if_missing(dir + L"\\streams.txt", kDefaultStreams);
    bool has_live_streams = false;
    for (auto& s : load_streams(dir + L"\\streams.txt")) {
        if (stations.size() >= startup_source_limit) {
            logf("custom-radio: source limit reached; remaining live streams were not added");
            break;
        }
        has_live_streams = true;
        stations.push_back(std::move(s));
    }
    // Plex: a source for each playlist named in plex.txt (and "library"); "*" adds the server's playlists
    // once they're read.
    write_text_if_missing(dir + L"\\plex.txt", kDefaultPlex);
    PlexSetup plex = load_plex(dir + L"\\plex.txt");
    std::vector<int> plex_station;   // per plex.sources entry: its station, or -1 ("*")
    if (plex.on()) {
        auto server=plex.cfg.server;
        while(!server.empty() && server.back()=='/')server.pop_back();
        if(server.find("://")==std::string::npos)server="http://"+server;
        plex_scope=source_key("plex:",server)+":";
        plex.cfg.dir = dir;
        for (const std::string& w : plex.sources) {
            if (w == "*") { plex_station.push_back(-1); continue; }
            if (stations.size() >= startup_source_limit) {
                plex_station.push_back(-1);
                continue;
            }
            fm::Station s;
            std::string lw = w;
            for (char& c : lw) c = (char)tolower((unsigned char)c);
            s.name = widen(lw == "library" ? std::string("Plex Library") : w);
            s.url = "plex:" + w;
            s.youtube = true;   // songs come in a list, like a YouTube playlist's
            plex_station.push_back((int)stations.size());
            stations.push_back(std::move(s));
        }
    } else if (!plex.cfg.server.empty() || !plex.cfg.token.empty()) {
        logf("plex: plex.txt needs both server= and token= filled in; Plex is off");
    }
    // Subsonic (Navidrome, Gonic, Airsonic, ...): the same, from subsonic.ini.
    write_text_if_missing(dir + L"\\subsonic.ini", fm::kDefaultSubsonicIni);
    fm::SubsonicConfig subsonic;
    if (std::string text; read_text(dir + L"\\subsonic.ini", text)) subsonic = fm::subsonic_parse(text);
    const auto subsonic_wanted = fm::subsonic_sources(subsonic);
    std::vector<int> subsonic_station;   // per subsonic_wanted entry: its station, or -1 ("*", or no room)
    if (subsonic.on()) {
        subsonic_scope=source_key("subsonic:",subsonic.server)+":";
        subsonic.dir = dir;
        for (const auto& w : subsonic_wanted) {
            if (w.kind == fm::SubsonicSource::all_playlists || stations.size() >= startup_source_limit) {
                subsonic_station.push_back(-1);
                continue;
            }
            fm::Station s;
            s.name = widen(w.name);
            s.url = "subsonic:" + (w.key.empty() ? "name:" + w.name : w.key);
            s.youtube = true;   // songs come in a list, like a YouTube playlist's
            subsonic_station.push_back((int)stations.size());
            stations.push_back(std::move(s));
        }
    } else if (!subsonic.server.empty() || !subsonic.username.empty() || !subsonic.password.empty()) {
        logf("subsonic: subsonic.ini needs server=, username= and password= filled in; Subsonic is off");
    }

    logf("custom-radio: %zu music files, mode=%s, data folder %s", files.size(),
         g_cfg.wheel_mode ? "wheel" : g_cfg.radio_off_mode ? "radio_off" : "hotkey", narrow(dir).c_str());

    if (HMODULE xi = LoadLibraryW(L"xinput1_4.dll"))
        g_xinput = reinterpret_cast<XInputGetStateFn>(GetProcAddress(xi, "XInputGetState"));
    fm::ds_pad_start(&logf);

    if (!api.has_natives()) {
        logf("custom-radio: host has no natives capability; plugin idle");
        flush_log_to_host();
        return VISE_OK;
    }
    if (!api.has_capability("script_tick")) {
        logf("custom-radio: host has no script_tick capability; plugin idle");
        flush_log_to_host();
        return VISE_OK;
    }
    if (stations.empty()) {
        // Nothing to play yet: Custom starts with an empty Local Music, which plays the songs put in the
        // music folder from now on (and YouTube links put in youtube.txt are added as they come).
        logf("custom-radio: no music files or YouTube links yet; songs put in %s\\music play a few seconds "
             "later, and links put in youtube.txt are added", narrow(dir).c_str());
        stations.push_back({L"Local Music", ""});
        g_has_local = true;
    }

    g_state_path = dir + L"\\state.ini";
    load_state();
    source_ids.fill({});
    for(size_t i=0;i<stations.size();++i){
        const auto& s=stations[i];
        if(s.media)source_ids[i]=s.media==1?"spotify":s.media==2?"apple":s.media==3?"tidal":"media";
        else if(s.url.empty())source_ids[i]="local";
        else if(s.url.starts_with("plex:")){
            const auto name=s.url.substr(5);
            source_ids[i]=upper(name)=="LIBRARY"?plex_id("library"):plex_scope+source_key("name:",name);
        }else if(s.url.starts_with("subsonic:")){
            const auto key=s.url.substr(9);
            source_ids[i]=key.starts_with("name:")?subsonic_scope+source_key("",key):subsonic_id(key);
        }else if(s.live_ffmpeg)source_ids[i]=source_key("stream:",s.url);
        else source_ids[i]=youtube_id(s.url);
    }
    const int start=initial_source(stations,plex.on() || subsonic.on());
    if(pending_source.empty() && g_saved_id.empty() && !g_saved_source.empty() &&
       narrow(stations[start].name)==g_saved_source)g_saved_id=source_ids[start];
    logf("custom-radio: Custom starts on its last source: %s", narrow(stations[start].name).c_str());
    fm::yt_cache_init(dir,g_cfg.yt_cache_mb);
    fm::yt_set_preload(g_cfg.yt_preload,g_cfg.yt_preload_songs,g_cfg.yt_preload_mb);
    {
        fm::LevelConfig lc;
        lc.on = g_cfg.level_songs;
        lc.target = g_cfg.level_target;
        lc.album = g_cfg.level_album;
        fm::level_start(&logf, dir, lc, files);
    }
    {   // Watch the music folder for new songs (also when it's empty: then Local Music appears with them)
        CreateDirectoryW((dir + L"\\music").c_str(), nullptr);
        g_watch_quit = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        g_watch = std::thread(watch_music, dir + L"\\music", files);
    }
    // Separate stations: the sources turned on for Custom that become stations of their own (apps, links, and each
    // Plex / Subsonic playlist named in plex.txt / subsonic.ini; the server's "*" playlists, added later, stay on Custom).
    const bool separate = g_cfg.wheel_mode && g_cfg.game_sound && g_cfg.separate_stations;
    load_sources_off();
    std::vector<AutoSource> autos;
    if (separate)
        for (size_t k = 0; k < stations.size(); ++k) {
            const fm::Station& st = stations[k];
            if (k < source_ids.size() && g_sources_off.count(source_ids[k])) continue;   // switched off: no station
            if (st.media || st.youtube || !st.url.empty()) autos.push_back({st, (int)k});
        }
    if (g_cfg.remember_position && !g_resume_song.empty() && start >= 0 && (size_t)start < source_ids.size() &&
        g_resume_source == source_ids[start]) {
        g_engine.set_resume(start, widen(g_resume_song), g_resume_pos);
        logf("custom-radio: remember position: starts on the song you were on, at %u:%02u", (unsigned)g_resume_pos / 60,
             (unsigned)g_resume_pos % 60);
    }
    g_engine.start(&logf, std::move(stations), std::move(files), g_cfg.shuffle, g_cfg.volume, start);
    {   // Your sources: the ones switched off aren't Custom's
        int off = 0;
        for (int i = 0; i < (int)g_engine.station_count() && i < (int)source_ids.size(); ++i)
            if (!source_ids[i].empty() && !app_source(source_ids[i]) && g_sources_off.count(source_ids[i])) {
                set_custom_source_off(i, true);
                off += g_engine.station_off(i) ? 1 : 0;
            }
        if (off) logf("custom-radio: %d source(s) switched off (Your sources)", off);
    }
    bool x_media[5] = {};   // a station of your own uses this app (1 Spotify, 2 Apple Music, 3 TIDAL, 4 Media app)
    if (!separate && g_cfg.wheel_mode && g_cfg.game_sound)
        logf("stations: separate_stations=0: Custom holds all your sources (as always); stations\\ folders are not on the wheel");
    g_started_separate = separate;
    fm::real_station_set_many(separate);
    if (separate) {   // The stations of your own
        find_extra_stations(dir, autos);
        std::vector<uint32_t> hashes;
        std::vector<std::pair<uint32_t, std::string>> names;
        std::vector<std::wstring> logos(1);
        for (size_t i = 0; i < g_extras.size(); ++i) {
            ExtraStation& s = g_extras[i];
            hashes.push_back(s.hash);
            names.emplace_back(s.hash, s.name);
            logos.push_back(s.logo);
            if (!s.members.empty()) {   // a group: one engine, a source per station in it (the source button switches)
                std::vector<fm::Station> srcs;
                std::string list;
                size_t total = 0;
                for (auto& m : s.members) {
                    fm::Station st = m.src;
                    st.name = widen(m.name);
                    if (!m.streaming) {
                        if (m.files.empty()) { logf("stations: group %s: %s has no songs yet; left out of the group", s.name.c_str(), m.name.c_str()); continue; }
                        total += m.files.size();
                        st.files = std::make_shared<const std::vector<std::wstring>>(std::move(m.files));
                    }
                    const int k = (int)srcs.size();
                    if (st.media) x_media[st.media] = true;
                    if (server_source(st)) {
                        if (m.custom_index >= 0) g_server_x[m.custom_index] = {(int)i, k};
                    } else if (st.youtube) {
                        bool moved = false;
                        if (m.custom_index >= 0 && g_has_local)
                            for (int& to : yt_station)
                                if (to == m.custom_index) { to = -(int(i) * 256 + k) - 1; moved = true; break; }
                        if (!moved) { yt_urls.push_back(st.url); yt_station.push_back(-(int(i) * 256 + k) - 1); }
                    }
                    list += (list.empty() ? "" : ", ") + m.name;
                    m.source = k;
                    srcs.push_back(std::move(st));
                }
                if (!srcs.empty()) {
                    const bool first_media = srcs[0].media != 0;
                    g_xeng[i] = std::make_unique<fm::RadioEngine>();
                    g_xeng[i]->set_feed(int(i) + 1);
                    g_xeng[i]->set_game_feed(true);
                    g_xeng[i]->start(&logf, std::move(srcs), {}, s.shuffle < 0 ? g_cfg.shuffle : s.shuffle != 0,
                                     s.volume < 0 ? g_cfg.volume : s.volume, 0);
                    for (const auto& m : s.members)
                        if (m.source >= 0) {
                            g_xeng[i]->set_source_volume(m.source, m.volume);
                            g_xeng[i]->set_source_shuffle(m.source, m.shuffle);
                        }
                    g_xeng[i]->set_radio_clock(g_cfg.radio_clock);
                    if (first_media) g_xeng[i]->request_media();
                    fm::real_station_set_feed(int(i) + 1, int(i) + 1);
                }
                logf("stations: your station %zu: \"%s\" (id %d, %08X): a group of %s (%zu local song(s)), %s", i + 1, s.name.c_str(), s.id,
                     s.hash, list.empty() ? "nothing to play yet (plays Custom's music)" : list.c_str(), total,
                     s.logo.empty() ? "Custom's logo" : s.logo.rfind(s.dir + L"\\logo.", 0) == 0 ? "its own logo"
                                                      : "its first station's logo");
                continue;
            }
            const size_t songs = s.files.size();
            if (songs || s.streaming) {
                g_xeng[i] = std::make_unique<fm::RadioEngine>();
                g_xeng[i]->set_feed(int(i) + 1);
                g_xeng[i]->set_game_feed(true);
                const std::vector<std::wstring> known = s.files;   // for its folder watch (below)
                g_xeng[i]->start(&logf, {s.src}, std::move(s.files), s.shuffle < 0 ? g_cfg.shuffle : s.shuffle != 0,
                                 s.volume < 0 ? g_cfg.volume : s.volume, 0);
                g_xeng[i]->set_radio_clock(g_cfg.radio_clock);
                if (s.src.media) { x_media[s.src.media] = true; g_xeng[i]->request_media(); }
                if (server_source(s.src)) {   // its songs come from the server's list (take_server_lists)
                    if (s.custom_index >= 0) g_server_x[s.custom_index] = {(int)i, 0};
                    else logf("stations: %s plays %s, which is not turned on in plex.txt / subsonic.ini: no songs", s.name.c_str(),
                              s.src.url.c_str());
                } else if (s.src.youtube) {   // its songs come from the YouTube reader (yt_start below)
                    // A link of Custom's that is taken off it: its list goes to this station instead (read once).
                    bool moved = false;
                    if (s.custom_index >= 0 && g_has_local)
                        for (int& to : yt_station)
                            if (to == s.custom_index) { to = -int(i) * 256 - 1; moved = true; break; }
                    if (!moved) {
                        yt_urls.push_back(s.src.url);
                        yt_station.push_back(-int(i) * 256 - 1);
                    }
                }
                fm::real_station_set_feed(int(i) + 1, int(i) + 1);
                // Songs added to (or taken from) its folder while the game runs (chunk B).
                if (!s.streaming && songs)
                    g_xwatch[i] = std::thread(watch_folder, s.dir, known, g_xeng[i].get());
            }
            const char* what = s.src.media == 1 ? "Spotify" : s.src.media == 2 ? "Apple Music" : s.src.media == 3 ? "TIDAL"
                             : s.src.media == 4 ? "the Media app" : s.src.live_ffmpeg ? "an internet radio stream"
                             : s.src.url.rfind("plex:", 0) == 0 ? "a Plex playlist" : s.src.url.rfind("subsonic:", 0) == 0
                             ? "a Subsonic playlist" : s.src.youtube ? "a YouTube link" : !s.src.url.empty() ? "a stream link" : nullptr;
            if (what)
                logf("stations: your station %zu: \"%s\" (id %d, %08X): plays %s, %s", i + 1, s.name.c_str(), s.id, s.hash, what,
                     s.logo.empty() ? "Custom's logo" : "its own logo");
            else
                logf("stations: your station %zu: \"%s\" (id %d, %08X): %zu song(s)%s, %s", i + 1, s.name.c_str(), s.id, s.hash,
                     songs, songs ? "" : " (plays Custom's music)", s.logo.empty() ? "Custom's logo" : "its own logo");
        }
        if (g_extras.empty()) logf("stations: no stations of your own (no sources besides music\\, no folders in stations\\)");
        // Every source its own station: a source that has its station is taken off Custom (it comes back with the
        // switch off). Custom keeps your music folder (Local Music, there even with no songs yet).
        if (g_has_local) {
            int off = 0;
            for (const auto& s : g_extras) {
                if (s.custom_index > 0) { g_engine.set_station_off(s.custom_index, true); g_moved_sources.insert(s.custom_index); ++off; }
                for (const auto& m : s.members)
                    if (m.custom_index > 0) { g_engine.set_station_off(m.custom_index, true); g_moved_sources.insert(m.custom_index); ++off; }
            }
            if (off) logf("stations: %d source(s) moved from Custom to stations of their own; Custom plays your music folder", off);
        } else if (!g_extras.empty()) {
            logf("stations: Custom has no songs in music\\, so it keeps its other sources too");
        }
        fm::wheel_set_extra_stations((int)hashes.size(), hashes.data());
        if (g_game_sound) apply_world_own();
        {   // The wheel's song lines: a station with its own music answers with its lines, the others with Custom's.
            std::vector<std::pair<uint32_t, int>> own;
            for (size_t i = 0; i < g_extras.size(); ++i) own.emplace_back(g_extras[i].hash, g_xeng[i] ? int(i) + 1 : 0);
            fm::song_hook_set_own_stations(own);
        }
        fm::text_hook_set_station_names(std::move(names));
        g_station_logo_files = logos;   // VISE's pictures for them (below, with Custom's logo)
        fm::custom_logo_set_station_logos(std::move(logos));
    }
    if (g_cfg.wheel_mode) collect_absent_stations(dir);   // (also with the switch or game sound off)
    g_engine.set_radio_clock(g_cfg.radio_clock);
    g_engine.set_repeat_count(g_cfg.repeat_count);
    {
        fm::SpotifyConfig sc;
        sc.player = g_cfg.spotify_player;
        sc.launch = g_cfg.spotify_launch;
        sc.apple_player = g_cfg.apple_music_player;
        sc.apple_launch = g_cfg.apple_music_launch;
        sc.tidal_launch = g_cfg.tidal_launch;
        fm::spotify_set_available(spotify_on || x_media[1], g_cfg.apple_music || x_media[2], tidal_on || x_media[3]);
        fm::spotify_set_media_app(g_cfg.media_app || x_media[4]);
        fm::spotify_start(&logf, sc);
        fm::spotcap_set_boost_db(g_cfg.spotify_boost);
        fm::spotcap_set_apple_boost_db(g_cfg.apple_music_boost);
        fm::game_feed_set_boost_db(g_cfg.music_boost);
    }
    if (!yt_urls.empty() || has_live_streams) {
        fm::yt_start(&logf, yt_config(), yt_urls, [yt_station](int i, std::vector<fm::YtTrack> t) {
            if (i < 0 || i >= (int)yt_station.size()) return;
            const int to = yt_station[i];
            if (to >= 0) g_engine.set_tracks(to, std::move(t));
            else {   // a station's (station * 256 + its source)
                const int v = -to - 1, x = v / 256, k = v % 256;
                if (x < fm::kMaxExtraStations && g_xeng[x]) g_xeng[x]->set_tracks(k, std::move(t));
            }
        });
    }
    if (plex.on()) {
        fm::plex_start(&logf, plex.cfg, plex.sources, server_list_sink("plex", plex_station, plex_id));
    }
    if (subsonic.on()) {
        fm::subsonic_start(&logf, subsonic, subsonic_wanted, server_list_sink("subsonic", subsonic_station, subsonic_id));
    }
    g_game_vol = g_cfg.game_radio_volume;
    if (g_cfg.media_slider >= 0 && g_cfg.media_slider < 6)
        fm::radio_volume_hook_install(&logf, fm::kSliderVars[g_cfg.media_slider]);
    if (g_cfg.wheel_mode && (g_cfg.play_from_radios || g_game_sound)) fm::radio_objects_install(&logf);
    logf("custom-radio: remembered: last choice %s", g_last_custom ? "Custom" : "another station");
    g_engine_started = true;

    // Custom's own logo: drawn into the hidden Thrillbilly station's logo slot (station_icon -1).
    if (g_cfg.wheel_mode && !g_cfg.custom_logo.empty()) {
        const std::wstring logo = dir + L"\\" + widen(g_cfg.custom_logo);
        const auto choice = choose_logo(g_cfg, logo);
        if (choice != LogoChoice::station) {
            const bool bundled = choice == LogoChoice::bundled;
            g_logo_file = bundled ? std::wstring{} : logo;
            logf("logo: using %s as Custom's logo", bundled ? "bundled CUSTOM artwork" : g_cfg.custom_logo.c_str());
            // "<logo>-off.png" beside it: the wheel shows that while Custom isn't the station that plays.
            const std::wstring off = fm::logo_off_file(logo);
            if (!off.empty())
                logf("logo: %s shows while Custom isn't tuned in", narrow(off.substr(off.find_last_of(L"\\/") + 1)).c_str());
            // VISE 0.4+ shows pictures on the wheel itself. Only without that does the plugin change the logo in the
            // game's DirectStorage reads, which every texture and shader goes through (issue #101).
            // The old way hangs loading on newer runners (Larp City 1.3.1, vodka 1.8, #101, #119), so it only runs
            // when logo_hook=1 asks for it.
            const bool pictures = fm::logo_pictures_start(&logf, g_logo_file, off);
            if (pictures || g_cfg.logo_hook) {
                fm::wheel_set_icon_slot(-1);
                if (!pictures) start_logo_hook();
            } else {
                logf("logo: this VISE can't show pictures on the wheel (updating VISE helps), so Custom keeps a "
                     "station's logo. logo_hook=1 in radio.ini puts yours in the old way, which can freeze loading on "
                     "newer runners");
            }
        }
    }
    // The stations of your own (#128): each logo is a VISE picture of its own, and the station's place on the wheel
    // asks for that picture's key, which VISE answers. Nothing is added to the game's texture pack and no game reads
    // are hooked (the plugin's own hook, which can freeze loading on newer runners, #101 #119, only with logo_hook=1).
    if (g_cfg.wheel_mode && !g_extras.empty() && !g_logo_hook) {
        if (g_cfg.logo_hook) {
            logf("logo: your stations' logos come from the plugin's own hook (logo_hook=1)");
            start_logo_hook();
        } else {
            const std::vector<uint64_t> keys = fm::logo_pictures_stations(&logf, g_station_logo_files);
            int own = 0;
            for (size_t i = 1; i < keys.size(); ++i)
                if (keys[i]) { fm::wheel_set_extra_logo(int(i), keys[i]); ++own; }
            if (keys.empty())
                logf("logo: this VISE can't show pictures on the wheel (VISE 0.4 or later can): your stations show Custom's logo");
            else if (own)
                logf("logo: %d station(s) of yours get their own logo from VISE's pictures", own);
        }
    }

    fm::overlay_bind_vise_hud(api.get());   // VISE 0.5+: the HUD draws in VISE's overlay, not in windows
    fm::overlay_set_frame_hook(&pause_menu_frame);   // the settings page while no script ticks come (#70)
    if (api.register_tick(&on_tick, nullptr, &g_tick) == VISE_OK) {
        g_tick_registered = true;
        // custom_text=0 leaves the game's text lookup alone entirely, so translation mods keep it (#121).
        if (g_cfg.wheel_mode && g_cfg.custom_text) fm::text_hook_install(&logf,kTemplateLabel);
        fm::pause_row::install(&logf,g_menu.act,host);
        logf("custom-radio: ready. %s", g_cfg.wheel_mode ? "Pick Custom on the radio wheel in a vehicle."
                                   : g_cfg.radio_off_mode ? "Set the radio wheel to OFF in a vehicle to hear Custom."
                                   : (g_cfg.key_toggle || g_cfg.pad_toggle) ? "In a vehicle use your assigned toggle."
                                   : "Hotkey mode: assign Toggle Custom Radio in Settings first.");
    }
    flush_log_to_host();
    return VISE_OK;
}

VISE_PLUGIN_SHUTDOWN(const vise_host_api_v1* host)
{
    if (g_host.get() != host) return;
    fm::overlay_set_frame_hook(nullptr);
    { std::lock_guard<std::recursive_mutex> wait(g_pause_menu_mu); }   // a frame that was serving the page is done
    fm::overlay_unbind_vise_hud();
    if (g_tick_registered) g_host.unregister_tick(g_tick);
    fm::radio_volume_set(1.0f);
    g_game_vol_applied = -1;
    g_tick_registered = false;
    native_panel.close();
    volume_saves.flush(GetTickCount64(),true);
    fm::pause_row::shutdown();
    if (g_muted_veh.valid()) {
        const vise::game::NativeInvoker inv(g_host);
        set_vehicle_radio_volume(inv, g_muted_veh, 1.0f);
        g_muted_veh = {};
    }
    fm::overlay_stop();
    g_lyrics.stop();
    g_cover.stop();
    fm::yt_stop();
    fm::plex_stop();
    remember_position(true);
    fm::logo_off_stop();
    fm::subsonic_stop();
    fm::custom_logo_stop();
    fm::radio_objects_uninstall();
    fm::world_mix_uninstall();
    fm::game_audio_uninstall();
    fm::ds_pad_stop();
    if (g_watch_quit) SetEvent(g_watch_quit);   // before level_stop: the watches hand new songs to it
    if (g_watch.joinable()) g_watch.join();
    for (auto& t : g_xwatch)
        if (t.joinable()) t.join();
    if (g_watch_quit) { CloseHandle(g_watch_quit); g_watch_quit = nullptr; }
    fm::level_stop();
    if (g_engine_started) g_engine.stop();
    for (auto& e : g_xeng)
        if (e) { e->stop(); e.reset(); }
    fm::spotify_stop(); // also releases capture before returning
    g_engine_started = false;
    flush_log_to_host();
    if (g_log_file) { fclose(g_log_file); g_log_file = nullptr; }
    g_host = vise::Host(nullptr);
}
