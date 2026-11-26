#include "ps2_host_gamepads.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <iostream>

#if defined(PS2X_HAS_SDL3)
#include <SDL3/SDL.h>
#endif

namespace ps2_host_gamepads
{
    namespace
    {
        extern "C"
        {
            struct GlfwGamepadState
            {
                unsigned char buttons[15];
                float axes[6];
            };
            int glfwJoystickIsGamepad(int jid);
            int glfwGetGamepadState(int jid, GlfwGamepadState *state);
            const char *glfwGetGamepadName(int jid);
        }

        bool sdlRequested()
        {
            static const bool requested = []
            {
                const char *v = std::getenv("PS2X_SDL_INPUT");
                return !(v && (std::strcmp(v, "0") == 0 || std::strcmp(v, "false") == 0));
            }();
            return requested;
        }

        struct Motors
        {
            uint16_t large = 0u;
            uint16_t small = 0u;
            bool operator==(const Motors &) const = default;
        };

        struct Device
        {
#if defined(PS2X_HAS_SDL3)
            SDL_Gamepad *gamepad = nullptr;
            SDL_JoystickID id = 0;
#endif
            std::string name;
            Style style = Style::Unknown; // from the name, set with it
            Motors wanted;
            Motors sent;
            std::chrono::steady_clock::time_point sentAt;
        };

        std::array<Device, kMaxDevices> g_devices;
        VirtualPad g_virtual;           // merged into device 0 while live (window thread)
        float g_rumble0[2] = {};        // device 0's motors as setRumble got them
        bool g_sdl = false; // SDL is open and owns the devices; false = GLFW's gamepads

        // GLFW's names come from SDL_GameControllerDB ("PS4 Controller", "PS5 Controller", "Xbox Controller",
        // "XInput Gamepad (GLFW)"); SDL3's SDL_GetGamepadName gives the same kind of names.
        Style styleFromName(const std::string &name)
        {
            std::string lower(name);
            for (char &ch : lower)
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            auto has = [&](const char *part) { return lower.find(part) != std::string::npos; };
            if (has("playstation") || has("dualshock") || has("dualsense") || has("sony") || has("ps3") || has("ps4") || has("ps5"))
                return Style::PlayStation;
            if (has("nintendo") || has("switch") || has("joy-con") || has("joycon"))
                return Style::Nintendo;
            // Steam Input's virtual pad ("Steam Virtual Gamepad") stands for whatever controller Steam is reading: Xbox
            // letters unless SDL could tell the type (above). A Steam Controller or Steam Deck by name: Steam's art.
#if !defined(_WIN32)
            // On a Steam Deck (SteamDeck=1: Steam sets it, and GHR does when the board says so) Steam Input's virtual pad
            // is the Deck's own controls unless SDL named another controller: Steam's art.
            if (has("steam virtual") || has("steam deck"))
            {
                const char *deck = std::getenv("SteamDeck");
                if (has("steam deck") || (deck && deck[0] == '1' && deck[1] == '\0'))
                    return Style::Steam;
            }
#endif
            if (has("steam virtual") || has("xbox") || has("x-box") || has("xinput"))
                return Style::Xbox;
            if (has("steam"))
                return Style::Steam;
            return Style::Unknown;
        }

        // The GLFW gamepad button for each Button (-1: GLFW has no such button).
        constexpr std::array<int, ButtonCount> kGlfwButtons{0, 1, 2, 3, 6, 8, 7, 9, 10, 4, 5, 11, 13, 14, 12, -1, -1, -1, -1, -1, -1};

#if defined(PS2X_HAS_SDL3)
        static_assert(SDL_GAMEPAD_BUTTON_SOUTH == South && SDL_GAMEPAD_BUTTON_DPAD_RIGHT == DPadRight &&
                      SDL_GAMEPAD_BUTTON_TOUCHPAD == Touchpad && SDL_GAMEPAD_AXIS_RIGHT_TRIGGER == RightTrigger);

        // Like PCSX2's SDLInputSource: the player index SDL gives the controller (an Xbox controller's XInput number)
        // when it is free, else the lowest free number.
        void addGamepad(SDL_JoystickID id)
        {
            for (const Device &device : g_devices)
                if (device.gamepad && device.id == id)
                    return;
            SDL_Gamepad *gamepad = SDL_OpenGamepad(id);
            if (!gamepad)
            {
                std::cerr << "[input] could not open controller " << id << ": " << SDL_GetError() << std::endl;
                return;
            }
            int slot = SDL_GetGamepadPlayerIndex(gamepad);
            if (slot < 0 || slot >= kMaxDevices || g_devices[static_cast<size_t>(slot)].gamepad)
            {
                slot = -1;
                for (int i = 0; i < kMaxDevices && slot < 0; ++i)
                    if (!g_devices[static_cast<size_t>(i)].gamepad)
                        slot = i;
            }
            if (slot < 0)
            {
                SDL_CloseGamepad(gamepad);
                return;
            }
            Device &device = g_devices[static_cast<size_t>(slot)];
            device = Device{};
            device.gamepad = gamepad;
            device.id = id;
            const char *name = SDL_GetGamepadName(gamepad);
            device.name = name ? name : "Controller";
            // SDL knows the controller family (an XInput pad is an Xbox 360 controller whatever its name); the name
            // decides for the rest.
            // Valve's own hardware (vendor 0x28DE) is a Steam Deck or Steam Controller, except Steam Input's virtual pad
            // (product 0x11FF), which SDL reports as the controller it stands for when Steam says so.
#if defined(_WIN32)
            const bool valveHardware = SDL_GetGamepadVendor(gamepad) == 0x28DE && SDL_GetGamepadProduct(gamepad) != 0x11FF;
#else
            // On a Steam Deck the virtual pad SDL could not name after another controller (it reads as an Xbox 360
            // pad called "Steam Virtual Gamepad") is the Deck's own controls: Steam's art too.
            const char *deck = std::getenv("SteamDeck");
            const bool deckVirtual = deck && std::strcmp(deck, "1") == 0 && SDL_GetGamepadVendor(gamepad) == 0x28DE &&
                                     SDL_GetGamepadProduct(gamepad) == 0x11FF && styleFromName(device.name) == Style::Steam;
            const bool valveHardware =
                deckVirtual || (SDL_GetGamepadVendor(gamepad) == 0x28DE && SDL_GetGamepadProduct(gamepad) != 0x11FF);
#endif
            switch (valveHardware ? SDL_GAMEPAD_TYPE_UNKNOWN : SDL_GetGamepadType(gamepad))
            {
            case SDL_GAMEPAD_TYPE_XBOX360:
            case SDL_GAMEPAD_TYPE_XBOXONE:
                device.style = Style::Xbox;
                break;
            case SDL_GAMEPAD_TYPE_PS3:
            case SDL_GAMEPAD_TYPE_PS4:
            case SDL_GAMEPAD_TYPE_PS5:
                device.style = Style::PlayStation;
                break;
            case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
            case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
            case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
            case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:
                device.style = Style::Nintendo;
                break;
            default:
                device.style = valveHardware ? Style::Steam : styleFromName(device.name);
                break;
            }
            static const char *const kStyleNames[] = {"other", "Xbox", "PlayStation", "Nintendo", "Steam"};
            std::cerr << "[input] SDL-" << slot << ": " << device.name << " (" << kStyleNames[static_cast<int>(device.style)]
                      << " buttons)" << std::endl;
        }

        void removeGamepad(SDL_JoystickID id)
        {
            for (size_t i = 0; i < g_devices.size(); ++i)
            {
                Device &device = g_devices[i];
                if (device.gamepad && device.id == id)
                {
                    std::cerr << "[input] SDL-" << i << " disconnected: " << device.name << std::endl;
                    SDL_CloseGamepad(device.gamepad);
                    device = Device{};
                }
            }
        }

        bool openSdl()
        {
            // SDL has no window of its own here (the window is raylib's), so it must read controllers in the
            // background; it must not take over Ctrl+C in the console either.
            SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
            SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
            if (!SDL_Init(SDL_INIT_GAMEPAD))
            {
                std::cerr << "[input] SDL could not start (" << SDL_GetError() << "); using GLFW's gamepads" << std::endl;
                return false;
            }
            std::cerr << "[input] controllers through SDL " << SDL_MAJOR_VERSION << "." << SDL_MINOR_VERSION << "."
                      << SDL_MICRO_VERSION << std::endl;
            return true;
        }

        void updateRumble()
        {
            constexpr auto kRefresh = std::chrono::milliseconds(500);
            constexpr uint32_t kDurationMs = 1000u; // stops by itself if the game stops sending
            const auto now = std::chrono::steady_clock::now();
            for (Device &device : g_devices)
            {
                if (!device.gamepad)
                    continue;
                const bool running = device.wanted.large != 0u || device.wanted.small != 0u;
                if (device.wanted == device.sent && !(running && now - device.sentAt >= kRefresh))
                    continue;
                SDL_RumbleGamepad(device.gamepad, device.wanted.large, device.wanted.small, running ? kDurationMs : 0u);
                device.sent = device.wanted;
                device.sentAt = now;
            }
        }
#endif

        void updateGlfwNames()
        {
            for (int i = 0; i < kMaxDevices; ++i)
            {
                Device &device = g_devices[static_cast<size_t>(i)];
                const bool present = glfwJoystickIsGamepad(i) != 0;
                if (present && device.name.empty())
                {
                    const char *name = glfwGetGamepadName(i);
                    device.name = name ? name : "Controller";
                    device.style = styleFromName(device.name);
                    std::cerr << "[input] SDL-" << i << " (GLFW gamepad " << i << "): " << device.name << std::endl;
                }
                else if (!present && !device.name.empty())
                {
                    std::cerr << "[input] SDL-" << i << " disconnected: " << device.name << std::endl;
                    device.name.clear();
                    device.style = Style::Unknown;
                }
            }
        }
    }

    void update()
    {
        static const bool started = []
        {
#if defined(PS2X_HAS_SDL3)
            if (sdlRequested())
                g_sdl = openSdl();
#else
            if (sdlRequested())
                std::cerr << "[input] built without SDL3; using GLFW's gamepads" << std::endl;
#endif
            if (!g_sdl)
                std::cerr << "[input] controllers through GLFW (no vibration)" << std::endl;
            return true;
        }();
        (void)started;
#if defined(PS2X_HAS_SDL3)
        if (g_sdl)
        {
            SDL_Event event;
            while (SDL_PollEvent(&event))
            {
                if (event.type == SDL_EVENT_GAMEPAD_ADDED)
                    addGamepad(event.gdevice.which);
                else if (event.type == SDL_EVENT_GAMEPAD_REMOVED)
                    removeGamepad(event.gdevice.which);
            }
            updateRumble();
            return;
        }
#endif
        static auto lastScan = std::chrono::steady_clock::time_point{};
        const auto now = std::chrono::steady_clock::now();
        if (now - lastScan >= std::chrono::seconds(1))
        {
            lastScan = now;
            updateGlfwNames();
        }
    }

    bool connected(int device)
    {
        if (device < 0 || device >= kMaxDevices)
            return false;
        if (device == 0 && g_virtual.live)
            return true;
#if defined(PS2X_HAS_SDL3)
        if (g_sdl)
            return g_devices[static_cast<size_t>(device)].gamepad != nullptr;
#endif
        return glfwJoystickIsGamepad(device) != 0;
    }

    bool button(int device, Button button)
    {
        if (device < 0 || device >= kMaxDevices || button < 0 || button >= ButtonCount)
            return false;
        if (device == 0 && g_virtual.live && (g_virtual.buttons & (1u << button)) != 0u)
            return true;
#if defined(PS2X_HAS_SDL3)
        if (g_sdl)
        {
            SDL_Gamepad *gamepad = g_devices[static_cast<size_t>(device)].gamepad;
            return gamepad && SDL_GetGamepadButton(gamepad, static_cast<SDL_GamepadButton>(button));
        }
#endif
        const int glfw = kGlfwButtons[static_cast<size_t>(button)];
        GlfwGamepadState state{};
        return glfw >= 0 && glfwGetGamepadState(device, &state) && state.buttons[glfw] != 0u;
    }

    bool hasButton(int device, Button button)
    {
        if (device < 0 || device >= kMaxDevices || button < 0 || button >= ButtonCount)
            return false;
        // The headset's controllers: the standard buttons, no Guide (System is the runtime's), no paddles or touchpad.
        if (device == 0 && g_virtual.live && button <= DPadRight && button != Guide)
            return true;
#if defined(PS2X_HAS_SDL3)
        if (g_sdl)
        {
            SDL_Gamepad *gamepad = g_devices[static_cast<size_t>(device)].gamepad;
            return gamepad && SDL_GamepadHasButton(gamepad, static_cast<SDL_GamepadButton>(button));
        }
#endif
        return kGlfwButtons[static_cast<size_t>(button)] >= 0 && glfwJoystickIsGamepad(device) != 0;
    }

    static float sdlAxis(int device, Axis axis);

    float axis(int device, Axis axis)
    {
        if (device < 0 || device >= kMaxDevices || axis < 0 || axis >= AxisCount)
            return 0.0f;
        if (device == 0 && g_virtual.live)
        {
            const float own = sdlAxis(device, axis);
            const float merged = g_virtual.axes[axis];
            return std::fabs(merged) > std::fabs(own) ? merged : own;
        }
        return sdlAxis(device, axis);
    }

    static float sdlAxis(int device, Axis axis)
    {
        const bool trigger = axis == LeftTrigger || axis == RightTrigger;
#if defined(PS2X_HAS_SDL3)
        if (g_sdl)
        {
            SDL_Gamepad *gamepad = g_devices[static_cast<size_t>(device)].gamepad;
            if (!gamepad)
                return 0.0f;
            const float value = static_cast<float>(SDL_GetGamepadAxis(gamepad, static_cast<SDL_GamepadAxis>(axis))) / 32767.0f;
            return std::clamp(value, trigger ? 0.0f : -1.0f, 1.0f);
        }
#endif
        GlfwGamepadState state{};
        if (!glfwGetGamepadState(device, &state))
            return 0.0f;
        const float value = state.axes[axis];
        return trigger ? std::clamp((value + 1.0f) * 0.5f, 0.0f, 1.0f) : std::clamp(value, -1.0f, 1.0f);
    }

    void setRumble(int device, float large, float small)
    {
        if (device < 0 || device >= kMaxDevices)
            return;
        auto motor = [](float value)
        { return static_cast<uint16_t>(std::clamp(value, 0.0f, 1.0f) * 65535.0f + 0.5f); };
        g_devices[static_cast<size_t>(device)].wanted = {motor(large), motor(small)};
        if (device == 0)
        {
            g_rumble0[0] = std::clamp(large, 0.0f, 1.0f);
            g_rumble0[1] = std::clamp(small, 0.0f, 1.0f);
        }
    }

    void setVirtualPad(const VirtualPad &pad)
    {
        if (pad.live != g_virtual.live)
            std::cerr << "[input] SDL-0: " << (pad.live ? "the headset's controllers (OpenXR) merged in" : "the headset's controllers gone")
                      << std::endl;
        g_virtual = pad;
    }

    void virtualRumble(float &large, float &small)
    {
        large = g_rumble0[0];
        small = g_rumble0[1];
    }

    std::vector<DeviceInfo> devices()
    {
        std::vector<DeviceInfo> list;
        for (int i = 0; i < kMaxDevices; ++i)
            if (connected(i))
                list.push_back({i, i == 0 && g_virtual.live && g_devices[0].name.empty() ? "Headset controllers" : g_devices[static_cast<size_t>(i)].name});
        return list;
    }

    Style style(int device)
    {
        // Cleared when the controller goes (SDL at once, GLFW within the 1-s name scan): no extra poll per call.
        if (device < 0 || device >= kMaxDevices)
            return Style::Unknown;
        // The Frame's controllers with nothing from SDL in slot 0: Valve's hardware, Steam's art (as Steam Input's pad
        // gets on the Frame, where Steam sets SteamDeck=1).
        if (device == 0 && g_virtual.live && g_devices[0].name.empty())
            return Style::Steam;
        return g_devices[static_cast<size_t>(device)].style;
    }
}
