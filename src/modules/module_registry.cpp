#include "modules/module_registry.hpp"

#include "modules/combat/aim_assist.hpp"
#include "modules/utility/anti_bot.hpp"
#include "modules/visual/anti_debuff.hpp"
#include "modules/combat/auto_block.hpp"
#include "modules/combat/bucket_placement.hpp"
#include "modules/combat/auto_clicker.hpp"
#include "modules/utility/auto_pot.hpp"
#include "modules/utility/auto_rod.hpp"
#include "modules/utility/auto_soup.hpp"
#include "modules/world/auto_tool.hpp"
#include "modules/combat/auto_weapon.hpp"
#include "modules/combat/backtrack.hpp"
#include "modules/world/bed_defender.hpp"
#include "modules/visual/bed_esp.hpp"
#include "modules/utility/bed_tracker.hpp"
#include "modules/utility/blink.hpp"
#include "modules/visual/block_esp.hpp"
#include "modules/world/block_in.hpp"
#include "modules/world/bridge_assist.hpp"
#include "modules/visual/chams.hpp"
#include "modules/visual/chest_esp.hpp"
#include "modules/utility/chest_stealer.hpp"
#include "modules/world/clutch.hpp"
#include "modules/combat/criticals.hpp"
#include "modules/utility/debug.hpp"
#include "modules/utility/fake_lag.hpp"
#include "modules/movement/fast_accel.hpp"
#include "modules/world/fast_mine.hpp"
#include "modules/world/fast_place.hpp"
#include "modules/utility/fast_drop.hpp"
#include "modules/visual/free_look.hpp"
#include "modules/utility/friends.hpp"
#include "modules/world/ghost_hand.hpp"
#include "modules/visual/gui.hpp"
#include "modules/combat/hitboxes.hpp"
#include "modules/combat/hit_select.hpp"
#include "modules/visual/indicators.hpp"
#include "modules/movement/instant_stop.hpp"
#include "modules/utility/inv_manager.hpp"
#include "modules/movement/inv_walk.hpp"
#include "modules/visual/item_esp.hpp"
#include "modules/utility/item_use_fix.hpp"
#include "modules/movement/keep_sprint.hpp"
#include "modules/combat/knockback_delay.hpp"
#include "modules/combat/knockback_displace.hpp"
#include "modules/combat/lag_range.hpp"
#include "modules/visual/mod_overlay.hpp"
#include "modules/combat/more_kb.hpp"
#include "modules/visual/name_tags.hpp"
#include "modules/utility/no_hit_delay.hpp"
#include "modules/visual/no_hurt_cam.hpp"
#include "modules/utility/no_item_release.hpp"
#include "modules/movement/no_jump_delay.hpp"
#include "modules/movement/no_slow.hpp"
#include "modules/visual/notifications.hpp"
#include "modules/utility/no_use_delay.hpp"
#include "modules/movement/null_move.hpp"
#include "modules/visual/outline.hpp"
#include "modules/combat/piercing.hpp"
#include "modules/utility/ping_fix.hpp"
#include "modules/visual/player_esp.hpp"
#include "modules/visual/pointers.hpp"
#include "modules/combat/reach.hpp"
#include "modules/utility/refill.hpp"
#include "modules/movement/safe_walk.hpp"
#include "modules/movement/sprint.hpp"
#include "modules/combat/sprint_reset.hpp"
#include "modules/movement/strafe.hpp"
#include "modules/utility/teams.hpp"
#include "modules/utility/timer.hpp"
#include "modules/combat/timer_range.hpp"
#include "modules/visual/trajectories.hpp"
#include "modules/combat/velocity.hpp"
#include "modules/combat/weapons.hpp"

namespace slinky::modules {

events::Module* const* get_module_registry() noexcept {
    static events::Module* const s_registry[kModuleRegistryCount] = {
        get_aim_assist_module(),         // [ 0] Aim Assist
        get_anti_bot_module(),           // [ 1] Anti Bot
        get_anti_debuff_module(),        // [ 2] Anti Debuff
        get_auto_block_module(),         // [ 3] Auto Block
        get_auto_clicker_module(),       // [ 4] Auto Clicker
        get_auto_pot_module(),           // [ 5] Auto Pot
        get_auto_rod_module(),           // [ 6] Auto Rod
        get_auto_soup_module(),          // [ 7] Auto Soup
        get_auto_tool_module(),          // [ 8] Auto Tool
        get_auto_weapon_module(),        // [ 9] Auto Weapon
        get_backtrack_module(),          // [10] Backtrack
        get_bed_defender_module(),       // [11] Bed Defender
        get_bed_esp_module(),            // [12] Bed ESP
        get_bed_tracker_module(),        // [13] Bed Tracker
        get_blink_module(),              // [14] Blink
        get_block_esp_module(),          // [15] Block ESP
        get_block_in_module(),           // [16] Block In
        get_bridge_assist_module(),      // [17] Bridge Assist
        get_bucket_placement_module(),   // [18] Bucket Placement
        get_chams_module(),              // [19] Chams
        get_chest_esp_module(),          // [20] Chest ESP
        get_chest_stealer_module(),      // [21] Chest Stealer
        get_clutch_module(),             // [22] Clutch
        get_criticals_module(),          // [23] Criticals
        get_debug_module(),              // [24] Debug
        get_fake_lag_module(),           // [25] Fake Lag
        get_fast_accel_module(),         // [26] Fast Accel
        get_fast_drop_module(),          // [27] Fast Drop
        get_fast_mine_module(),          // [28] Fast Mine
        get_fast_place_module(),         // [29] Fast Place
        get_free_look_module(),          // [30] Free Look
        get_friends_module(),            // [31] Friends
        get_ghost_hand_module(),         // [32] Ghost Hand
        get_gui_module(),                // [33] GUI
        get_hitboxes_module(),           // [34] Hitboxes
        get_hit_select_module(),         // [35] Hit Select
        get_indicators_module(),         // [36] Indicators
        get_instant_stop_module(),       // [37] Instant Stop
        get_inv_manager_module(),        // [38] Inv Manager
        get_inv_walk_module(),           // [39] Inv Walk
        get_item_esp_module(),           // [40] Item ESP
        get_item_use_fix_module(),       // [41] Item Use Fix
        get_keep_sprint_module(),        // [42] Keep Sprint
        get_knockback_delay_module(),    // [43] Knockback Delay
        get_knockback_displace_module(), // [44] Knockback Displace
        get_lag_range_module(),          // [45] Lag Range
        get_mod_overlay_module(),        // [46] Mod Overlay
        get_more_kb_module(),            // [47] More KB
        get_name_tags_module(),          // [48] Name Tags
        get_no_hit_delay_module(),       // [49] No Hit Delay
        get_no_hurt_cam_module(),        // [50] No Hurt Cam
        get_no_item_release_module(),    // [51] No Item Release
        get_no_jump_delay_module(),      // [52] No Jump Delay
        get_no_slow_module(),            // [53] No Slow
        get_notifications_module(),      // [54] Notifications
        get_no_use_delay_module(),       // [55] No Use Delay
        get_null_move_module(),          // [56] Null Move
        get_outline_module(),            // [57] Outline
        get_piercing_module(),           // [58] Piercing
        get_ping_fix_module(),           // [59] Ping Fix
        get_player_esp_module(),         // [60] Player ESP
        get_pointers_module(),           // [61] Pointers
        get_reach_module(),              // [62] Reach
        get_refill_module(),             // [63] Refill
        get_safe_walk_module(),          // [64] Safe Walk
        get_sprint_module(),             // [65] Sprint
        get_sprint_reset_module(),       // [66] Sprint Reset
        get_strafe_module(),             // [67] Strafe
        get_teams_module(),              // [68] Teams
        get_timer_module(),              // [69] Timer
        get_timer_range_module(),        // [70] Timer Range
        get_trajectories_module(),       // [71] Trajectories
        get_velocity_module(),           // [72] Velocity
        get_weapons_module(),            // [73] Weapons
    };
    return s_registry;
}

} // namespace slinky::modules
