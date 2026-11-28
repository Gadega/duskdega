#include <algorithm>
#include <array>

#include <dolphin/pad.h>
#include <io/pad.h>

#include "debug_menu.hpp"

namespace {
constexpr u32 Connected = 1;
constexpr u32 RumbleCapability = 1 << 4;
bool initialized = false;
std::array<PADStatus, PAD_CHANMAX> previous{};
std::array<bool, PAD_CHANMAX> connected{};
std::array<bool, PAD_CHANMAX> hasSample{};
u16 rawDigital[PAD_CHANMAX][2]{};

s8 axis(u16 value, bool invert = false) {
    const int centered = std::min<int>(value, 255) - 128;
    return std::clamp(invert ? -centered : centered, -127, 127);
}

PADStatus translate(const padData& data) {
    PADStatus out{};
    const auto bits1 = data.button[PAD_BUTTON_OFFSET_DIGITAL1];
    const auto bits2 = data.button[PAD_BUTTON_OFFSET_DIGITAL2];
    const auto digital = [&](u16 bits, u16 mask, u16 button) {
        if ((bits & mask) != 0) {
            out.button |= button;
        }
    };
    digital(bits1, PAD_CTRL_LEFT, PAD_BUTTON_LEFT);
    digital(bits1, PAD_CTRL_RIGHT, PAD_BUTTON_RIGHT);
    digital(bits1, PAD_CTRL_UP, PAD_BUTTON_UP);
    digital(bits1, PAD_CTRL_DOWN, PAD_BUTTON_DOWN);
    digital(bits1, PAD_CTRL_START, PAD_BUTTON_START);
    digital(bits2, PAD_CTRL_CROSS, PAD_BUTTON_A);
    digital(bits2, PAD_CTRL_CIRCLE, PAD_BUTTON_B);
    digital(bits2, PAD_CTRL_SQUARE, PAD_BUTTON_X);
    digital(bits2, PAD_CTRL_TRIANGLE, PAD_BUTTON_Y);
    digital(bits2, PAD_CTRL_R1, PAD_TRIGGER_Z);
    digital(bits2, PAD_CTRL_L2, PAD_TRIGGER_L);
    digital(bits2, PAD_CTRL_R2, PAD_TRIGGER_R);

    if (bits1 & PAD_CTRL_SELECT) out.extButton |= PAD_BUTTON_BACK;
    if (bits1 & PAD_CTRL_L3) out.extButton |= PAD_BUTTON_LEFT_STICK;
    if (bits1 & PAD_CTRL_R3) out.extButton |= PAD_BUTTON_RIGHT_STICK;
    out.stickX = axis(data.button[PAD_BUTTON_OFFSET_ANALOG_LEFT_X]);
    out.stickY = axis(data.button[PAD_BUTTON_OFFSET_ANALOG_LEFT_Y], true);
    out.substickX = axis(data.button[PAD_BUTTON_OFFSET_ANALOG_RIGHT_X]);
    out.substickY = axis(data.button[PAD_BUTTON_OFFSET_ANALOG_RIGHT_Y], true);
    const auto pressure = [&](unsigned field, u16 digitalMask) -> u8 {
        if (data.len > static_cast<s32>(field)) {
            return std::min<u16>(data.button[field], 255);
        }
        return (bits2 & digitalMask) ? 255 : 0;
    };
    out.triggerLeft = pressure(PAD_BUTTON_OFFSET_PRESS_L2, PAD_CTRL_L2);
    out.triggerRight = pressure(PAD_BUTTON_OFFSET_PRESS_R2, PAD_CTRL_R2);
    out.analogA = pressure(PAD_BUTTON_OFFSET_PRESS_CROSS, PAD_CTRL_CROSS);
    out.analogB = pressure(PAD_BUTTON_OFFSET_PRESS_CIRCLE, PAD_CTRL_CIRCLE);
    return out;
}
}

BOOL PADInit() {
    if (!initialized) {
        const u32 result = ioPadInit(PAD_CHANMAX);
        initialized = result == PAD_OK || result == PAD_ERROR_ALREADY_INITIALIZED;
    }
    return initialized;
}

u32 PADRead(PADStatus* status) {
    if (!status) {
        return 0;
    }
    padInfo2 info{};
    const bool available = PADInit() && ioPadGetInfo2(&info) == PAD_OK;
    u32 rumble = 0;
    for (u32 port = 0; port < PAD_CHANMAX; ++port) {
        const bool present = available && (info.port_status[port] & Connected) != 0;
        status[port] = {};
        if (!present) {
            connected[port] = false;
            hasSample[port] = false;
            status[port].err = PAD_ERR_NO_CONTROLLER;
            continue;
        }
        if (!connected[port]) {
            connected[port] = true;
            if (info.device_capability[port] & (1u << 1)) {
                ioPadSetPortSetting(port, PAD_SETTINGS_PRESS_ON);
            }
        }
        if (info.device_capability[port] & RumbleCapability) {
            rumble |= PAD_CHAN0_BIT >> port;
        }
        padData data{};
        if (ioPadGetData(port, &data) != PAD_OK) {
            status[port].err = PAD_ERR_TRANSFER;
        } else if (data.len > PAD_BUTTON_OFFSET_ANALOG_LEFT_Y) {
            previous[port] = status[port] = translate(data);
            hasSample[port] = true;
            rawDigital[port][0] = data.button[PAD_BUTTON_OFFSET_DIGITAL1];
            rawDigital[port][1] = data.button[PAD_BUTTON_OFFSET_DIGITAL2];
        } else if (hasSample[port]) {
            // The PS3 sends nothing while the pad does not change: the last state stands.
            status[port] = previous[port];
        } else {
            status[port].err = PAD_ERR_NOT_READY;
        }
        if (port == 0 && hasSample[port]) {
            // The debug menu (SELECT) and screenshots (L3) see every read, fresh or repeated, and while the menu
            // has the pad the game gets an idle pad in both cases.
            ps3::menu::onPad(rawDigital[port][0], rawDigital[port][1], status[port]);
        }
    }
    return rumble;
}

BOOL PADReset(u32 mask) {
    if (!PADInit()) {
        return FALSE;
    }
    for (u32 port = 0; port < PAD_CHANMAX; ++port) {
        if ((mask & (PAD_CHAN0_BIT >> port)) != 0) {
            ioPadClearBuf(port);
            hasSample[port] = false;
        }
    }
    return TRUE;
}

BOOL PADRecalibrate(u32 mask) { return PADReset(mask); }
void PADSetSpec(u32) {}
void PADSetAnalogMode(u32) {}

void PADControlMotor(u32 port, u32 command) {
    if (port >= PAD_CHANMAX || command > PAD_MOTOR_STOP_HARD || !connected[port]) {
        return;
    }
    padActParam actuation{};
    if (command == PAD_MOTOR_RUMBLE) {
        actuation.small_motor = 1;
        actuation.large_motor = 160;
    }
    ioPadSetActDirect(port, &actuation);
}

void PADControlAllMotors(const u32* commands) {
    if (!commands) {
        return;
    }
    for (u32 port = 0; port < PAD_CHANMAX; ++port) {
        PADControlMotor(port, commands[port]);
    }
}
