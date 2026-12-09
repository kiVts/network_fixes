#pragma once
#include "host_guard.h"

#include <cstdint>

namespace host_guard {

struct RuleRow {
    Rule rule;
    uintptr_t serializer = 0;
    bool item_fields = false; // reads an item record (type at +0): also needs the item serializer's layout
    uintptr_t bound_in = 0;   // a function holding a bound a field check uses: its signature must pass too
};

constexpr double kWorld = 1e8;      // metres: far past any tile; positions beyond it are refused
constexpr double kReach = 100; // metres from the sender's character: throws, flares, bombs (lag on a moving vehicle)
constexpr double kSlotMax = 10;     // character inventory slots 0..10 (10: outfit)
constexpr double kItemTypeMax = 0x1ff; // well above the game's item types, so new ones keep working
constexpr double kCreatureTypeMax = 0x68;
constexpr uintptr_t kCreatureTable = 0x1404f8e50;

inline constexpr Field self(uint16_t off) { return {FieldKind::self_character_u32, off}; }
inline constexpr Field slot(uint16_t off) { return {FieldKind::u32_range, off, 1, 0, kSlotMax}; }
inline constexpr Field item(uint16_t off) { return {FieldKind::u32_range, off, 1, 0, kItemTypeMax}; }
inline constexpr Field pos(uint16_t off) { return {FieldKind::finite_f64, off, 3, 0, kWorld}; }
inline constexpr Field vec3f(uint16_t off, double bound) { return {FieldKind::finite_f32, off, 3, 0, bound}; }
inline constexpr Field near(uint16_t off) { return {FieldKind::near_f64, off, 1, 0, kReach}; }
inline constexpr Field creature(uint16_t off) { return {FieldKind::u32_range, off, 1, 0, kCreatureTypeMax}; }
inline constexpr Field matrix(uint16_t off) { return {FieldKind::finite_f64, off, 16, 0, kWorld}; }

// Rates (a second, burst) per sender and rule, from what an unmodified client sends: one request message per network
// tick (60/s), interactions behind the game's 20-tick cooldown (~3/s), menus per click or slider step.
constexpr float kInteract = 20, kInteractBurst = 60, kMenu = 30, kMenuBurst = 60;

inline constexpr RuleRow kRuleRows[] = {
    // --- admins only (offered in the player list, cheat and debug menus) ---
    {{"ban_steam_id", Need::admin}},
    {{"purchase_islands_all", Need::admin}},
    // a file name under the game's own folder
    {{"debug_spawn_vehicle", Need::admin, {{FieldKind::safe_path, 0x90}}}, 0x14022fdf0},
    {{"debug_spawn_character", Need::admin, {{FieldKind::u32_range, 0xa4, 1, 0, kItemTypeMax}}}, 0x14022fe20},
    {{"spawn_emp", Need::admin, {pos(0x10), {FieldKind::finite_f32, 0x2c, 2, 0, 1e5}}}, 0x140221950},
    {{"strike_lightning", Need::admin}},
    // Admin even when the settings menu isn't locked to admins.
    {{"clear_radiation", Need::admin}},

    // --- only the host's own code sends these ---
    {{"spawn_coal", Need::host}},
    {{"damage_raycast", Need::host}},
    {{"weld_drill_rods", Need::host}},
    {{"unweld_drill_rods", Need::host}},
    {{"spawn_drill_rod_storage", Need::host}},
    {{"damage_player", Need::host}},
    {{"snap_rope", Need::host}}, // only the host's held-interaction code (is_host gate) sends it

    // --- the workbench: authorised players and admins, while the game's settings allow it ---
    {{"use_workbench", Need::authorised, {}, 1, 4, 0, 0, setting::vehicle_spawning}},
    {{"edit_vehicle", Need::authorised, {}, 1, 4, 0, 0, setting::vehicle_spawning}},
    {{"teleport_vehicle", Need::authorised, {}, 1, 4, 0, 0, setting::teleport_vehicle, false, Special::teleport_vehicle}, 0x14021f790},
    {{"map_vehicle_pressed", Need::authorised, {}, 5, 10, 0, 0, setting::teleport_vehicle}},

    // --- about the sender's own character only ---
    {{"sync_character_health", Need::any, {self(0x10), {FieldKind::finite_f32, 0x18, 1, 0, 1e6}, {FieldKind::finite_f32, 0x20, 2, 0, 1e6}}}, 0x14021fcb0},
    {{"sync_item_slot", Need::any, {self(0x10), slot(0x14), item(0x18)}}, 0x140231300, true},
    {{"discard_inventory_item", Need::any, {self(0x30), slot(0x10), item(0x14), vec3f(0xb8, 2000)}}, 0x140231430, true},
    {{"collect_fish", Need::any, {self(0x30), slot(0x10), item(0x14)}}, 0x140231510, true},
    {{"reload_handheld_equipment", Need::any, {self(0x10)}}, 0x14021d950},
    {{"pickup_movable_object", Need::any, {self(0x10)}, kInteract, kInteractBurst}, 0x14021c3e0},
    {{"detach_character_from_seat", Need::any, {self(0x10)}}, 0x14021ba00},
    // a seat for the sender's character or the one it carries; carrying and leading: the sender's own character
    {{"attach_character_to_seat", Need::any, {}, 0, 0, 0, 0, 0, false, Special::seat}, 0x14022f930},
    {{"attach_character_to_character", Need::any, {}, 0, 0, 0, 0, 0, false, Special::carry}, 0x14021d950},
    {{"character_follow_character", Need::any, {}, 0, 0, 0, 0, 0, false, Special::follow}, 0x14021d950},
    // first aid kit, defibrillator, medical seat: their amounts only; others within reach
    {{"recover_character", Need::any, {}, 2, 4, 0, 0, 0, false, Special::recover}, 0x14021ecf0},
    // handheld weapons: their projectile types, fired next to the sender's own character
    {{"spawn_projectile", Need::any, {self(0x4c), {FieldKind::u32_range, 0x10, 1, 3, 5}, {FieldKind::finite_f64, 0x18, 3, 0, 100}, vec3f(0x30, 5000), vec3f(0x3c, 1e6), {FieldKind::finite_f32, 0x48, 1, 0, 1e6}}, 40, 80, 0, 0, 0, true}, 0x140223800},

    // --- inventory slots 0..10 and known item types ---
    {{"use_vehicle_inventory", Need::any, {slot(0x10), item(0x38)}}, 0x140230430, true},
    {{"collect_dynamic_item", Need::any, {slot(0x10), item(0x14), slot(0x34), item(0x38)}, kInteract, kInteractBurst}, 0x140231370, true},
    {{"on_use_inventory_equipment", Need::any, {slot(0x10), item(0x14), vec3f(0x30, kWorld)}}, 0x140231620, true},
    {{"use_rope_hook", Need::any, {slot(0x24), item(0x28)}, kInteract, kInteractBurst}, 0x1402316c0, true},
    {{"reload_ammo_belt", Need::any, {slot(0x24), item(0x28)}, kInteract, kInteractBurst}, 0x140231860, true},
    {{"load_coal", Need::any, {slot(0x24), item(0x28)}, kInteract, kInteractBurst}, 0x140231860, true},
    {{"load_fish", Need::any, {slot(0x24), item(0x28)}, kInteract, kInteractBurst}, 0x140231860, true},

    // --- vehicles: an honest repair always takes 2 (another amount repairs at once, or damages) ---
    {{"repair_vehicle", Need::any, {{FieldKind::u32_range, 0x40, 1, 2, 2}}, kInteract, kInteractBurst}, 0x14022f410},

    // --- positions and speeds: finite, inside the world; the game's settings for each kind of teleport ---
    {{"teleport", Need::any, {pos(0x10)}, 2, 4, 0, 0, 0, false, Special::teleport}, 0x140220920},
    {{"fast_travel", Need::any, {pos(0x10)}, 2, 4, 0, 0, 0, false, Special::fast_travel}, 0x14021df40},

    // --- thrown and placed by hand: next to the sender's character, as often as a player can; never in a ceasefire ---
    {{"launch_flare", Need::any, {near(0x10), vec3f(0x28, 2000)}, 5, 10}, 0x140231bf0},
    {{"launch_glowstick", Need::any, {near(0x10), vec3f(0x28, 2000)}, 5, 10}, 0x140223580},
    {{"spawn_grenade", Need::any, {near(0x10), vec3f(0x28, 2000)}, 3, 6, 0, 0, 0, true}, 0x1402320c0},
    // world placements near the sender; matrix finite (attached to a vehicle or object: rate only)
    {{"place_bomb", Need::any, {{FieldKind::bomb_position, 0, 1, 0, kReach}, {FieldKind::finite_f64, 0x30, 16, 0, kWorld}}, 3, 6, 0, 0, 0, true}, 0x140231f60},
    {{"detonate_bomb", Need::any, {}, 3, 6, 0, 0, 0, true}},

    // --- creatures: types inside the game's table (a larger one reads past it on the host) ---
    {{"spawn_creature", Need::any, {matrix(0x10), creature(0x90)}, 2, 5}, 0x14022ffa0, false, kCreatureTable},
    {{"debug_spawn_animal", Need::any, {matrix(0x10), creature(0x90)}, 2, 5}, 0x14022ffa0, false, kCreatureTable},

    // --- vehicle data the host serializes for one player: once per vehicle after it was announced ---
    {{"get_vehicle_data", Need::any, {}, 0, 0, 0x10, 10000}, 0x14021ba00},
    {{"get_vehicle_state", Need::any, {}, 0, 0, 0x10, 1000}, 0x14021ba00},

    // --- rates only: relayed to every player (or, voice, to every connection) ---
    {{"send_chat_message", Need::any, {}, 4, 16}},
    {{"send_voice_message", Need::any, {}, 60, 120}},
    {{"play_emote_index", Need::any, {}, 4, 8}},
    {{"play_equipment_sfx", Need::any, {}, 20, 40}},
    {{"use_interactable", Need::any, {}, kInteract, kInteractBurst}},
    {{"use_wardrobe", Need::any, {}, kInteract, kInteractBurst}},
    {{"purchase_island", Need::any, {}, kInteract, kInteractBurst}},
    {{"spawn_fish", Need::any, {}, kInteract, kInteractBurst}},
    {{"set_manual_door", Need::any, {}, kInteract, kInteractBurst}},
    {{"extinguish_vehicle_body_fire", Need::any, {}, kInteract, kInteractBurst}},
    {{"pet_creature", Need::any, {}, kInteract, kInteractBurst}},
    {{"hook_fish", Need::any, {}, kInteract, kInteractBurst}},
    {{"set_time_of_day", Need::any, {}, kMenu, kMenuBurst}},
    {{"set_time_of_day_percent", Need::any, {}, kMenu, kMenuBurst}},
    {{"set_time_of_day_stepping", Need::any, {}, kMenu, kMenuBurst}},
    {{"set_weather", Need::any, {}, kMenu, kMenuBurst}},
    {{"set_weather_parameters", Need::any, {}, kMenu, kMenuBurst}},
    {{"set_weather_stepping", Need::any, {}, kMenu, kMenuBurst}},
    {{"set_wind_direction", Need::any, {}, kMenu, kMenuBurst}},
    {{"set_wind_direction_stepping", Need::any, {}, kMenu, kMenuBurst}},
    {{"set_daylight_hours", Need::any, {}, kMenu, kMenuBurst}},
    {{"clear_fow", Need::any, {}, kMenu, kMenuBurst}},
    {{"sync_creative_menu_settings", Need::any, {}, kMenu, kMenuBurst}},
    {{"spawn_rogue_wave", Need::any, {}, kMenu, kMenuBurst}},
    {{"cancel_rogue_wave", Need::any, {}, kMenu, kMenuBurst}},
    {{"spawn_whirlpool", Need::any, {}, kMenu, kMenuBurst}},
    {{"spawn_tornado", Need::any, {}, kMenu, kMenuBurst}},
    {{"despawn_tornado", Need::any, {}, kMenu, kMenuBurst}},
    {{"spawn_meteor", Need::any, {}, kMenu, kMenuBurst}},
    {{"spawn_volcanic_eruption", Need::any, {}, kMenu, kMenuBurst}},
};

struct LeafBody {
    uintptr_t serializer; // original build
    const char* hex;
};
inline constexpr LeafBody kLeafBodies[] = {
    {0x14021ba00, "837a10044c8bc9722e807a14007515488b4208448b00448941104883420804834210fcc3418b4110488b4a0889014883420804834210fcc3"},
    {0x14021ba00, "807a14004c8bc98b4210751a83f804722d488b4208448b00448941104883420804834210fcc383f8047213418b4110488b4a0889014883420804834210fcc3"},
    {0x140220920, "837a1018723f807a1400488b4208751b0f10000f114110f20f104810f20f1149204883420818834210e8c30f1041100f1100f20f104920f20f1148104883420818834210e8c3"},
    {0x140220920, "807a14008b4210752483f8187242488b42080f10000f114110f20f104810f20f1149204883420818834210e8c383f818721e0f104110488b42080f1100f20f104920f20f1148104883420818834210e8c3"},
    {0x14021d950, "807a14004c8bc18b4210751183f8047259488b42088b0841894810eb0f83f8047248488b4a08418b40108901834210fc48834208048b421083f804722d807a14007514488b42088b08418948144883420804834210fcc3418b4014488b4a0889014883420804834210fcc3"},
    {0x14021c3e0, "807a14004c8bc9448b421075124183f804722c488b42088b0841894910eb13418bc04183f804721a488b4a08418b411089014883420804834210fc448b4210418bc0807a140075124183f804722c488b42088b0841894914eb104183f804721a488b4a08418b411489014883420804834210fc448b4210418bc041807918010fb64a14410f94c284c9751e4183f8017237488b4208440fb61048ffc048894208418d40ff894210eb1f4183f801722b488b4208448810ff4a1048ff42080fb64a148b421084c975124180fa010f94c0418841180fb64a148b421083f80c724184c9751f488b4208f20f1000f2410f11411c8b400841894124488342080c834210f4c3f2410f10411c488b4a08f20f1101418b4124894108488342080c834210f4c3"},
    {0x14021c3e0, "807a14004c8bc9448b421075124183f804722c488b42088b0841894910eb13418bc04183f804721a488b4a08418b411089014883420804834210fc448b4210418bc0807a140075124183f804722c488b42088b0841894914eb104183f804721a488b4a08418b411489014883420804834210fc448b4210418bc041807918010fb64a14410f94c284c9751e4183f8017237488b4208440fb61048ffc048894208418d40ff894210eb1f4183f8017215488b420844881048ff4208ff4a108b42100fb64a1484c975124180fa010f94c0418841180fb64a148b421083f80c724184c9751f488b4208f20f1000f2410f11411c8b400841894124488342080c834210f4c3f2410f10411c488b4a08f20f1101418b4124894108488342080c834210f4c3"},
    {0x14022f410, "807a14004c8bc18b4210751183f8047227488b42088b0841894810eb0f83f8047216488b4a08418b401089014883420804834210fc8b4210807a1400751183f8047227488b42088b0841894814eb0f83f8047216488b4a08418b401489014883420804834210fc8b4210807a1400751183f8047227488b42088b0841894818eb0f83f8047216488b4a08418b401889014883420804834210fc8b4210807a1400751183f8047227488b42088b084189481ceb0f83f8047216488b4a08418b401c89014883420804834210fc8b4210807a1400751183f8047227488b42088b0841894820eb0f83f8047216488b4a08418b402089014883420804834210fc8b4210807a1400751e83f8187241488b42080f1000410f114028f20f104810f2410f114838eb1c83f8187223488b4208410f1040280f1100f2410f104838f20f1148104883420818834210e88b421083f804722d807a14007514488b42088b08418948404883420804834210fcc3418b4040488b4a0889014883420804834210fcc3"},
    {0x14021f790, "807a14004c8bc9448b421075124183f8047229488b42088b0841894910eb104183f8047217488b4a08418b411089014883420804834210fc448b421041807914010f94c1807a140075264183f8017239488b42080fb60848ffc04889420880f901418d40ff8942100f94c041884114c34183f801721d488b4208880848ff4208ff4a10807a1400750a80f9010f94c041884114c3"},
};

// The game's settings: its getter (a static object) and the function whose name table gives each setting's offset (the
// offsets in setting:: are trusted only while it passes its signature).
constexpr uintptr_t kSettingsGetter = 0x140294520;
constexpr uintptr_t kSettingsNames = 0x1405acdc0; // lua_getGameSettings
// The world (vehicles, workbench groups): *(*(game + 0xce190) + 0x38), as the request handler passes it to
// teleport_vehicle's handler, whose signature vouches for the rings' offsets (vehicle_group_ok).
constexpr uintptr_t kTeleportVehicleHandler = 0x140786460;
constexpr size_t kGameWorldHolder = 0xce190;

// Connection messages (c_network_message_client_to_server_<name>) and their serializers (field layout checks).
struct MessageRow {
    const char* name;
    MessageKind kind;
    uintptr_t serializer; // 0: no fields read or written
};
inline constexpr MessageRow kMessageRows[] = {
    {"handshake", MessageKind::handshake, 0},
    {"set_loaded", MessageKind::set_loaded, 0},
    {"request", MessageKind::request, 0x14023a420},
    {"request_mod_file_download", MessageKind::mod_download, 0},
    {"request_spawn_vehicle", MessageKind::spawn_vehicle, 0x140239f30},
};
constexpr uintptr_t kItemSerializer = 0x14021af60;      // item record: type at +0
constexpr uintptr_t kPartListSerializer = 0x1408f66d0;

} // namespace host_guard
