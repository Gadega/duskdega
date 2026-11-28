// PS3 implementations of the Dusklight PC-layer services that the game code calls into.
// The PS3 build has no mod loader, RmlUi/ImGui front end, mouse, gyro or touch input, so these
// keep the exact "nothing installed" behaviour of the desktop implementations.

#include <array>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>

#include <dolphin/dvd.h>
#include <dolphin/gx.h>
#include <dolphin/thp.h>

#include "dusk/achievements.h"
#include "dusk/action_bindings.h"
#include "dusk/autosave.h"
#include "dusk/camera_operators.hpp"
#include "dusk/gamepad_color.h"
#include "dusk/gfx.hpp"
#include "dusk/gyro.h"
#include "dusk/hq_minimap.hpp"
#include "dusk/menu_pointer.h"
#include "dusk/mod_loader.hpp"
#include "dusk/mods/loader/native_module.hpp"
#include "dusk/mods/item.hpp"
#include "dusk/mods/svc/actor.hpp"
#include "dusk/mods/svc/audio_res/bst.hpp"
#include "dusk/mods/svc/audio_res/wsys.hpp"
#include "dusk/mods/svc/save.hpp"
#include "dusk/mods/svc/stage.hpp"
#include "dusk/mouse.h"
#include "dusk/touch_camera.h"
#include "dusk/audio/DuskAudioSystem.h"
#include "dusk/audio/DuskDsp.hpp"
#include "JSystem/JAudio2/JASAiCtrl.h"
#include "JSystem/JAudio2/JASChannel.h"
#include "JSystem/JAudio2/JASDSPChannel.h"
#include "JSystem/JAudio2/JASDSPInterface.h"
#include "JSystem/JAudio2/JASDriverIF.h"
#include "JSystem/JAudio2/JASHeapCtrl.h"
#include "dusk/imgui/ImGuiBloomWindow.hpp"
#include "dusk/speedrun.h"
#include "dusk/texture_replacements.hpp"
#include <aurora/texture.hpp>
#include "dusk/ui/controls.hpp"

#include "f_pc/f_pc_profile.h"
#include "d/d_stage.h"

class CPaneMgr;
class J2DPane;

// ---------------------------------------------------------------------------
// Mods: no mods are loaded, so every hook returns the vanilla value.
// ---------------------------------------------------------------------------
namespace dusk::mods::loader {
NativeModule::NativeModule() noexcept : handle(nullptr) {}
NativeModule::~NativeModule() = default;
}  // namespace dusk::mods::loader

namespace dusk::mods {
ModLoader& ModLoader::instance() {
    static ModLoader loader;
    return loader;
}
void ModLoader::init() {}
void ModLoader::tick() {}
void ModLoader::shutdown() {}

ItemCheckResolution item_check_resolve(const char*, uint8_t itemNo, fopAc_ac_c*) {
    return {.item = itemNo, .display_item = itemNo};
}
ItemCheckResolution item_check_resolve(uint32_t, uint8_t itemNo, fopAc_ac_c*) {
    return {.item = itemNo, .display_item = itemNo};
}
uint8_t item_check(const char*, uint8_t itemNo, fopAc_ac_c*) { return itemNo; }
ItemCheckResult item_check_commit(const char*, uint8_t itemNo, fopAc_ac_c*) {
    return {.tag = 0, .itemNo = itemNo, .displayItemNo = itemNo};
}
ItemCheckResult item_check_commit(uint32_t giveTag, uint8_t itemNo, fopAc_ac_c*) {
    return {.tag = giveTag, .itemNo = itemNo, .displayItemNo = itemNo};
}
uint8_t item_check_chest(uint8_t, uint8_t itemNo, fopAc_ac_c*) { return itemNo; }
uint8_t item_check_boss(uint8_t itemNo, fopAc_ac_c*) { return itemNo; }
uint8_t item_check_freestanding(uint8_t, uint8_t itemNo, fopAc_ac_c*) { return itemNo; }
uint8_t item_check_golden_wolf(uint16_t, uint8_t itemNo, fopAc_ac_c*) { return itemNo; }
uint8_t item_check_shop(uint8_t itemNo, fopAc_ac_c*) { return itemNo; }
uint32_t item_give_tag(const char*) { return 0; }
uint32_t item_give_tag_chest(uint8_t) { return 0; }
uint32_t item_give_tag_boss() { return 0; }
uint32_t item_give_tag_freestanding(uint8_t) { return 0; }
uint32_t item_give_tag_golden_wolf(uint16_t) { return 0; }
uint32_t item_give_tag_poe(uint8_t) { return 0; }
uint32_t item_give_tag_shop(uint8_t) { return 0; }
uint32_t item_give_tag_bug(uint8_t) { return 0; }
uint32_t item_give_tag_sky_character() { return 0; }
void item_check_enqueue_deferred(const char*, uint8_t) {}
bool item_check_enqueue(ItemCheckResult, ItemGiveMode) { return false; }
void item_check_complete(ItemCheckResult, fopAc_ac_c*) {}
void item_check_cancel(uint32_t) {}
void item_check_clear_committed() {}
void item_granted(uint8_t, uint32_t, fopAc_ac_c*) {}
uint32_t item_check_message(uint16_t, uint32_t messageId) { return messageId; }
bool item_give_queue_dispatching() { return false; }
uint32_t item_give_queue_take_tag() { return 0; }

bool camera_run_operators(dCamera_c*) { return false; }
void gfx_run_stage(GfxStage, const view_class*, const view_port_class*) {}
}  // namespace dusk::mods

namespace dusk::mods::svc {
void save_slot_new(uint32_t) {}
void save_slot_loaded(uint32_t) {}
void save_slot_written(uint32_t) {}
void save_slot_copied(uint32_t, uint32_t) {}
void save_slot_erased(uint32_t) {}
void save_no_slot() {}
// true keeps the actor: with no mods, nothing is edited or deleted.
bool stage_apply_actor_edits(void*, void*, size_t, int8_t) { return true; }
void stage_create_new_actors(int8_t, void (*)(void*, const void*, size_t), void*) {}

namespace actor_impl {
process_profile_definition* get_profile_from_proc_name(s16) { return nullptr; }
dStage_objectNameInf* get_stageinfo_from_full_name(const std::string&) { return nullptr; }
const char* get_full_name_from_proc_name(s16) { return ""; }
}  // namespace actor_impl

namespace audio_res::bst {
std::shared_ptr<SoundTableReplacementSlot> get_override_for(JAISoundID) { return {}; }
std::shared_ptr<SoundEffectReplacementSlot> get_override_for_se(JAISoundID) { return {}; }
std::shared_ptr<StreamReplacementSlot> get_override_for_stream(JAISoundID) { return {}; }
}  // namespace audio_res::bst

namespace audio_res::wsys {
absl::flat_hash_map<AudioWaveKey, AudioWaveReplacementValue> s_replacements;
std::mutex s_replacements_mutex;
AudioWaveReplacementValue::~AudioWaveReplacementValue() = default;
const JASWaveInfo* AudioWaveReplacementValue::getWaveInfo() const { return &wave_info; }
void const* AudioWaveReplacementValue::getAramBaseAddress() const { return data->get_data().data(); }
intptr_t AudioWaveReplacementValue::getWavePtr() const { return 0; }
std::unique_ptr<JASSampleDataReference> AudioWaveReplacementValue::getSampleReference() const {
    return nullptr;
}
}  // namespace audio_res::wsys
}  // namespace dusk::mods::svc

// ---------------------------------------------------------------------------
// Pointer, gyro, mouse and touch input do not exist on the PS3 pad.
// ---------------------------------------------------------------------------
namespace dusk::menu_pointer {
namespace {
State sState{};
}
void begin_game_frame() noexcept {}
void end_game_frame() noexcept {}
void begin_context(Context) noexcept {}
bool handle_fallthrough_pointer(f32, f32, Phase, bool, s32) noexcept { return false; }
bool active() noexcept { return false; }
bool enabled() noexcept { return false; }
bool mouse_capture_active() noexcept { return false; }
const State& state() noexcept { return sState; }
void set_hover_target(TargetId) noexcept {}
bool consume_click() noexcept { return false; }
bool peek_click() noexcept { return false; }
void set_dialog_choice(u8, bool) noexcept {}
bool get_dialog_choice(u8&) noexcept { return false; }
bool consume_dialog_click(u8&) noexcept { return false; }
void defer_activation(Context, TargetId) noexcept {}
bool consume_deferred_activation(Context, TargetId) noexcept { return false; }
void clear_deferred_activation(Context) noexcept {}
u32 suppressed_pad_buttons(u32) noexcept { return 0; }
void finish_pad_suppression_read(u32) noexcept {}
bool hit_rect(f32, f32, f32, f32, f32) noexcept { return false; }
bool hit_pane(CPaneMgr*, f32) noexcept { return false; }
bool hit_pane(J2DPane*, f32) noexcept { return false; }
}  // namespace dusk::menu_pointer

namespace dusk::gyro {
void getAimDeltas(float& yaw, float& pitch) { yaw = pitch = 0.0f; }
void rollgoalTick(bool, s16) {}
void rollgoalTableOffset(s16& ax, s16& az) { ax = az = 0; }
bool get_sensor_keep_alive() { return false; }
void set_sensor_keep_alive(bool) {}
bool rollgoal_gyro_enabled() { return false; }
}  // namespace dusk::gyro

namespace dusk::mouse {
void get_aim_deltas(float& yaw, float& pitch) { yaw = pitch = 0.0f; }
void get_camera_deltas(float& yaw, float& pitch) { yaw = pitch = 0.0f; }
}  // namespace dusk::mouse

namespace dusk::ui {
bool is_prelaunch_open() noexcept { return false; }
bool get_equip_target(int, EquipTarget&) noexcept { return false; }
void update_midna_icon_texture(J2DPane*) noexcept {}
}  // namespace dusk::ui

namespace dusk {
// Desktop input remapping is unavailable; every action is on its default GameCube button.
bool isActionBound(ActionBinds, u32) { return false; }
bool isActionBoundAnyPort(ActionBinds) { return false; }
void updateActionBindings() {}
bool getActionBindTrig(ActionBinds, u32) { return false; }

void ApplyBloomOverride() {}

namespace input {
void handleGamepadColor() {}
}

namespace hq_minimap {
void register_pointer(int, u8*) {}
void initialize_if_needed() {}
}  // namespace hq_minimap

AchievementSystem& AchievementSystem::get() {
    static AchievementSystem system;
    return system;
}
AchievementSystem::AchievementSystem() = default;
void AchievementSystem::tick() {}
void AchievementSystem::signal(const char*) {}
}  // namespace dusk

void toggleAutoSave(bool) {}
void triggerAutoSave() {}
void updateAutoSave() {}

namespace aurora::texture {
bool has_replacement(const GXTexObj*, const GXTlutObj*) { return false; }
}

// ---------------------------------------------------------------------------
// Movies (THP) are not decoded on PS3 yet; the movie player skips when init fails.
// ---------------------------------------------------------------------------
BOOL THPInit() { return FALSE; }
s32 THPVideoDecode(const void*, void*, void*, void*, void*) { return 1; }
u32 THPAudioDecode(s16*, const u8*, s32) { return 0; }

// ---------------------------------------------------------------------------
// SDL timing used by the frame pacer.
// ---------------------------------------------------------------------------
#include <lv2/systime.h>
#include <unistd.h>
extern "C" {
uint64_t SDL_GetTicksNS(void) { return sysGetSystemTime() * 1000ull; }
void SDL_DelayPrecise(uint64_t ns) {
    if (ns >= 1000) {
        usleep(static_cast<useconds_t>(ns / 1000));
    }
}
}

// ---------------------------------------------------------------------------
// Remaining desktop-only hooks reached from settings callbacks and menus.
// ---------------------------------------------------------------------------
#include "dusk/mods/loader/loader.hpp"
#include "dusk/ui/prelaunch.hpp"
#include "dusk/ui/touch_controls.hpp"
#include "lib/logging.hpp"
#include <cstdio>

namespace dusk::mods {
void fail_mod(LoadedMod&, ModResult, std::string_view) {}
}

namespace dusk::texture_replacements {
void reload() {}
}

namespace dusk::ui {
void apply_scale() {}
PrelaunchState& prelaunch_state() noexcept {
    static PrelaunchState state;
    return state;
}
void return_to_prelaunch() noexcept {}
void set_control_override(Control, ControlOverride) noexcept {}
void sync_virtual_input() noexcept {}
}  // namespace dusk::ui

namespace aurora {
AuroraConfig g_config{};
void log_internal(AuroraLogLevel level, const char* module, const char* message, unsigned int len) noexcept {
    std::printf("[%d] %s: %.*s\n", static_cast<int>(level), module ? module : "aurora", static_cast<int>(len), message);
    if (level == LOG_FATAL) {
        std::fflush(stdout);
        std::abort();
    }
}
}  // namespace aurora

extern "C" {
void VISetFrameBufferScale(float) {}
void aurora_set_pause_on_focus_lost(bool) {}
void aurora_set_resampler(AuroraSampler) {}
BOOL DVDChangeDir(const char*) { return FALSE; }
s32 DVDGetDriveStatus(void) { return DVD_STATE_END; }
s32 DVDCancel(volatile DVDCommandBlock*) { return 0; }
}

// The desktop UI loop in m_Do_main.cpp names the ImGui console; it never runs on PS3, so the
// symbol only needs storage (a variable's mangled name does not encode its type).
namespace dusk {
alignas(64) unsigned char g_imguiConsole[4096];
}

// ---------------------------------------------------------------------------
// There is no desktop window: the safe area is the whole picture.
// ---------------------------------------------------------------------------
#include <aurora/aurora.h>
struct SDL_Window;
struct SDL_Rect;
namespace aurora::window {
SDL_Window* get_sdl_window() { return nullptr; }
AuroraWindowSize get_window_size() { return {}; }
}  // namespace aurora::window
extern "C" bool SDL_GetWindowSafeArea(SDL_Window*, SDL_Rect*) { return false; }
