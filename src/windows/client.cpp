#define SDL_MAIN_HANDLED
#include "connection.hpp"
#include "resize.hpp"
#include "latency.hpp"
#include "launch.hpp"
#include "tile_render_policy.hpp"
#include <charconv>
#include "session_log.hpp"
#include "sdl_input.hpp"
#include <SDL3/SDL_main.h>
#include "waydisplay/wd_input.h"

#include <cmath>
#include <memory>
#include <set>
#include <string_view>

namespace waydisplay {

static void check(bool ok) {
    if (!ok) throw std::runtime_error(SDL_GetError());
}

// Only SDL's CPU surface API is used. Wrap the framebuffer for one blit at
// a time so a subsequent SERVER_CONFIG can safely reallocate it.
static void present(SDL_Window* window, Surface& surface) {
    const auto& c = surface.config;
    auto* dst = SDL_GetWindowSurface(window);
    check(dst != nullptr);
    std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> src(
        SDL_CreateSurfaceFrom(c.width, c.height, SDL_PIXELFORMAT_XRGB8888,
                              surface.pixels.data(), c.width * 4), SDL_DestroySurface);
    check(src != nullptr);
    const auto& damage = surface.damage;
    if (!damage.full && !damage.areas.empty() && dst->w == c.width && dst->h == c.height) {
        SDL_Rect rects[Damage::maxAreas];
        int count = 0;
        for (auto r : damage.areas) {
            auto& rect = rects[count++];
            rect = {r.x, r.y, r.w, r.h};
            check(SDL_BlitSurface(src.get(), &rect, dst, &rect));
        }
        check(SDL_UpdateWindowSurfaceRects(window, rects, count));
        return;
    }
    check(SDL_BlitSurfaceScaled(src.get(), nullptr, dst, nullptr, SDL_SCALEMODE_NEAREST));
    check(SDL_UpdateWindowSurface(window));
}

class Input {
    Connection& net;
    uint64_t sequence = 0;
    uint16_t x = 0, y = 0;
    std::set<uint16_t> keys, buttons;

    InputLatency timing;
    bool trace;

    uint64_t offered() {
        const uint64_t time = SDL_GetTicksNS() + 1;
        timing.offer(++sequence, time);
        if (trace) [[unlikely]]
            std::printf("perf-input: sequence=%llu offered_ns=%llu queued=1\n",
                        (unsigned long long)sequence, (unsigned long long)time);
        return time;
    }

    void key(uint16_t code, bool down) {
        auto& c = net.surface.config;
        net.input.message(WD_MSG_KEYBOARD_KEY, wd_keyboard_event_payload{
            c.session_id, c.connection_token, offered(), sequence, code, uint8_t(down)});
    }

    void desktop_menu(SDL_Window* window) {
        release();
        net.input.service();
        auto hwnd = static_cast<HWND>(SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
        POINT pt{};
        if (!hwnd || !GetCursorPos(&pt)) return;
        HMENU menu = CreatePopupMenu();
        if (!menu) return;
        AppendMenuW(menu, MF_STRING, 4, L"Launch application...");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, 1, L"Toggle taskbar");
        AppendMenuW(menu, MF_STRING, 2, L"Switch window");
        const bool grabbed = SDL_GetWindowKeyboardGrab(window);
        AppendMenuW(menu, MF_STRING, 3, grabbed ? L"Release keyboard" : L"Grab keyboard");
        int choice = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, pt.x, pt.y, 0, hwnd, nullptr);
        DestroyMenu(menu);
        if (choice == 4) launch.show(hwnd, net.surface.config);
        else if (choice == 3) {
            SDL_SetHint(SDL_HINT_ALLOW_ALT_TAB_WHILE_GRABBED, "0");
            if (!SDL_SetWindowKeyboardGrab(window, !grabbed))
                std::fprintf(stderr, "Keyboard grab failed: %s\n", SDL_GetError());
        } else if (choice == 1 || choice == 2) {
            const uint16_t code = choice == 1 ? WD_INPUT_TOGGLE_TASKBAR : WD_INPUT_CYCLE_WINDOWS;
            key(code, true);
            key(code, false);
        }
    }

    void pointer(uint16_t type, uint16_t button = 0, bool down = false, uint8_t axis = 0, int value = 0) {
        auto& c = net.surface.config;
        auto mods = SDL_GetModState();
        uint16_t mask = (mods & SDL_KMOD_ALT ? 1 : 0) | (mods & SDL_KMOD_SHIFT ? 2 : 0) |
                        (mods & SDL_KMOD_CTRL ? 4 : 0) | (mods & SDL_KMOD_GUI ? 8 : 0);
        net.input.message(WD_MSG_POINTER_EVENT, wd_pointer_event_payload{
            c.session_id, c.connection_token, offered(), sequence, type,
            x, y, button, uint8_t(down), axis, value, mask}, type == WD_POINTER_EVENT_MOTION);
    }

  public:
    RemoteLaunch launch;
    Input(Connection& connection, bool tracing) : net(connection), trace(tracing) {}

    void presented(uint64_t id, uint64_t time) {
        uint64_t elapsed;
        if (!timing.present(id, time, elapsed)) return;
        ++net.stats.input_present_samples;
        net.stats.input_present_sum_ns += elapsed;
        if (trace) {
            std::printf("perf-present: sequence=%llu presented_ns=%llu\n",
                        (unsigned long long)id, (unsigned long long)time);
            std::fflush(stdout);
        }
    }

    void release() {
        for (auto k : keys) key(k, false);
        for (auto b : buttons) pointer(WD_POINTER_EVENT_BUTTON, b);
        keys.clear();
        buttons.clear();
    }

    void handle(const SDL_Event& event, SDL_Window* window) {
        auto position = [&](float px, float py) {
            int w, h;
            check(SDL_GetWindowSize(window, &w, &h));
            const auto& c = net.surface.config;
            x = uint16_t(std::clamp(int(px * c.width / std::max(1, w)), 0, c.width - 1));
            y = uint16_t(std::clamp(int(py * c.height / std::max(1, h)), 0, c.height - 1));
        };
        switch (event.type) {
        case SDL_EVENT_WINDOW_FOCUS_LOST:
            release();
            break;
        case SDL_EVENT_KEY_DOWN:
        case SDL_EVENT_KEY_UP: {
            auto code = sdl_scancode_to_evdev(event.key.scancode);
            if (!code || event.key.repeat) break;
            if (event.key.down && event.key.scancode == SDL_SCANCODE_V && (event.key.mod & SDL_KMOD_CTRL) &&
                !(event.key.mod & (SDL_KMOD_ALT | SDL_KMOD_GUI)) &&
                net.clipboard.sync(net.selection, net.surface.config, true)) {
                net.input.service();
                net.selection.frame(WD_MSG_CLIPBOARD_PASTE, nullptr, 0);
                break;
            }
            if (event.key.down ? keys.insert(code).second : keys.erase(code) != 0)
                key(code, event.key.down);
            break;
        }
        case SDL_EVENT_MOUSE_MOTION:
            position(event.motion.x, event.motion.y);
            pointer(WD_POINTER_EVENT_MOTION);
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP: {
            const auto mods = SDL_GetModState();
            if (event.button.down && event.button.button == SDL_BUTTON_RIGHT && (mods & SDL_KMOD_CTRL) && (mods & SDL_KMOD_ALT)) {
                desktop_menu(window);
                break;
            }
            constexpr uint16_t codes[]{0, WD_INPUT_BUTTON_LEFT, WD_INPUT_BUTTON_MIDDLE,
                                       WD_INPUT_BUTTON_RIGHT, WD_INPUT_BUTTON_SIDE, WD_INPUT_BUTTON_EXTRA};
            if (!event.button.button || event.button.button >= std::size(codes)) break;
            auto code = codes[event.button.button];
            position(event.button.x, event.button.y);
            if (event.button.down ? buttons.insert(code).second : buttons.erase(code) != 0)
                pointer(WD_POINTER_EVENT_BUTTON, code, event.button.down);
            break;
        }
        case SDL_EVENT_MOUSE_WHEEL: {
            position(event.wheel.mouse_x, event.wheel.mouse_y);
            int scale = event.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -WD_CLIENT_WHEEL_AXIS_STEP : WD_CLIENT_WHEEL_AXIS_STEP;
            int vertical = int(std::round(-event.wheel.y * scale));
            int horizontal = int(std::round(event.wheel.x * scale));
            if (vertical) pointer(WD_POINTER_EVENT_AXIS, 0, false, WD_POINTER_AXIS_VERTICAL, vertical);
            if (horizontal) pointer(WD_POINTER_EVENT_AXIS, 0, false, WD_POINTER_AXIS_HORIZONTAL, horizontal);
            break;
        }
        }
    }
};

static void run(Settings& settings) {
    auto connection = std::make_unique<Connection>();
    auto& net = *connection;
    // SDL can otherwise implement window surfaces through a GPU texture.
    SDL_SetMainReady();
    check(SDL_SetHintWithPriority(SDL_HINT_FRAMEBUFFER_ACCELERATION, "0", SDL_HINT_OVERRIDE));
    check(SDL_Init(SDL_INIT_VIDEO));
    net.start(settings);
    auto& c = net.surface.config;
    std::unique_ptr<SDL_Window, decltype(&SDL_DestroyWindow)> window(
        SDL_CreateWindow("WayDisplay", c.width, c.height, SDL_WINDOW_RESIZABLE), SDL_DestroyWindow);
    check(window != nullptr);
    net.clipboard.owner = static_cast<HWND>(
        SDL_GetPointerProperty(SDL_GetWindowProperties(window.get()), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    if (net.clipboard.owner) setWindowIcons(net.clipboard.owner);
    if (settings.fullscreen) check(SDL_SetWindowFullscreen(window.get(), true));
    const char* tracing = SDL_getenv("WAYDISPLAY_PERF_TRACE");
    const bool trace = tracing && std::string_view(tracing) == "1";
    Input input(net, trace);
    WindowResize resize(c);
    bool sizeChanged = true;
    bool dirty = true, first = true;
    const auto warnAt = SDL_GetTicks() + 5000;
    bool waiting = settings.logging;
    const uint64_t interval = WD_NSEC_PER_SEC / settings.fps;
    uint64_t lastFrame = 0, lastRepair = 0, nextStats = SDL_GetTicks() + 1000;
    for (;;) {
        input.launch.update(net.control);
        SDL_Event event;
        for (int i = 0; i < 256 && SDL_PollEvent(&event); ++i) {
            if (event.type == SDL_EVENT_QUIT || event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
                input.release();
                net.input.service();
                return;
            }
            if (event.type == SDL_EVENT_WINDOW_RESIZED || event.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED ||
                event.type == SDL_EVENT_WINDOW_MINIMIZED || event.type == SDL_EVENT_WINDOW_RESTORED ||
                event.type == SDL_EVENT_WINDOW_MAXIMIZED || event.type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN ||
                event.type == SDL_EVENT_WINDOW_LEAVE_FULLSCREEN) [[unlikely]] {
                sizeChanged = true;
                net.surface.damage.reset(true);
                dirty = true;
            }
            if (event.type == SDL_EVENT_WINDOW_EXPOSED) {
                net.surface.damage.reset(true);
                dirty = true;
            }
            input.handle(event, window.get());
        }
        const auto nowNs = SDL_GetTicksNS();
        if (sizeChanged) [[unlikely]] {
            int width = 0, height = 0;
            if (!(SDL_GetWindowFlags(window.get()) & SDL_WINDOW_MINIMIZED))
                check(SDL_GetWindowSizeInPixels(window.get(), &width, &height));
            resize.observe(width, height, nowNs);
            sizeChanged = false;
        }
        wd_display_resize_payload request;
        if (resize.take(nowNs, c, request)) [[unlikely]] {
            net.control.message(WD_MSG_DISPLAY_RESIZE, request);
            if (settings.logging) std::printf("Requested display: %ux%u\n", unsigned(request.width), unsigned(request.height));
        }
        net.clipboard.sync(net.selection, c);
        const bool updated = net.pollNetwork(1);
        dirty |= updated;
        const auto now = SDL_GetTicks();
        if (now >= nextStats) {
            auto flags = SDL_GetWindowFlags(window.get());
            net.report(!(flags & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN)), flags & SDL_WINDOW_INPUT_FOCUS);
            nextStats = now + 1000;
        }
        if (waiting && !net.receivedTile && !net.receivedVideo && now >= warnAt) [[unlikely]] {
            waiting = false;
            if (net.surface.config.tile_transport == WD_TILE_TCP)
                std::fprintf(stderr, "No complete TCP tile after 5 seconds. Check server capture and transport logs.\n");
            else
                std::fprintf(stderr, "No complete tile after 5 seconds. TCP connected, local UDP port %u, datagrams received: %llu. "
                         "SSH -L forwards TCP only. Check UDP delivery from the server.\n",
                         unsigned(settings.udp), static_cast<unsigned long long>(net.datagrams));
        }
        const bool repair = net.surface.repairReady();
        if (!client_remote_frame_wait_ns(lastFrame, lastRepair, SDL_GetTicksNS(), interval, repair) &&
            !(SDL_GetWindowFlags(window.get()) & SDL_WINDOW_MINIMIZED)) {
            VideoWorker::Presentation picture;
            bool video = net.surface.videoOwner && net.decoder.take(net.surface.pixels, picture);
            if (!dirty && !video) continue;
            auto started = SDL_GetTicksNS();
            if (video) net.surface.damage.reset(true);
            present(window.get(), net.surface);
            const auto presented = SDL_GetTicksNS();
            if (!video && net.surface.inputSequence) input.presented(net.surface.inputSequence, presented);
            net.surface.presented();
            if (video || (!net.surface.videoOwner && net.paintedEpoch == c.content_epoch)) {
                const uint64_t elapsed = presented - started;
                if (trace) [[unlikely]]
                    std::printf("perf-frame: presented_ns=%llu\n", (unsigned long long)presented);
                ++net.stats.render_frames;
                ++net.stats.present_samples;
                net.stats.present_sum_ns += elapsed;
                if (elapsed > net.stats.present_max_ns) net.stats.present_max_ns = elapsed;
                if (video) {
                    ++net.stats.video_frames_presented;
                    net.stats.video_last_frame_id_presented = picture.id;
                    net.videoPresented = c.content_epoch;
                } else {
                    ++net.stats.tile_frames_presented;
                    net.tilePresented = c.content_epoch;
                }
                net.paintedEpoch = 0;
            }
            lastFrame = started;
            if (repair) lastRepair = started;
            if (video) {
                if (!net.receivedVideo) {
                    std::printf("Presented first software video frame: codec=%s size=%ux%u\n", videoName(c.video_codecs),
                                unsigned(c.width), unsigned(c.height));
                    std::fflush(stdout);
                }
                net.receivedVideo = true;
                waiting = false;
                if (trace) {
                    std::printf("perf-video-frame: presented_ns=%llu epoch=%llu frame=%llu\n",
                                (unsigned long long)presented, (unsigned long long)c.content_epoch, (unsigned long long)picture.id);
                    auto age = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - picture.received).count();
                    std::printf("windows-video time_us=%llu frame=%llu decode_us=%llu present_us=%lld skipped=%llu bytes=%llu\n",
                                (unsigned long long)(SDL_GetTicksNS() / 1000), (unsigned long long)picture.id, (unsigned long long)picture.decodeUs, (long long)age,
                                (unsigned long long)picture.skipped, (unsigned long long)net.videoBytes);
                    std::fflush(stdout);
                }
            }
            dirty = false;
            if (first && !video && net.receivedTile) {
                waiting = false;
                std::puts("Presented first tile update using SDL3 software surfaces");
                std::fflush(stdout);
                first = false;
            }
        }
    }
}
} // namespace waydisplay

int main(int argc, char** argv) {
    using namespace waydisplay;
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        std::puts("Usage: waydisplay-client.exe [SERVER_IPV4 [--video-mode auto|off|force] [--video-codec auto|h264|h265|av1] [--tile-transport auto|udp|tcp] [--link KiB/s] [--session-fps 1..240] [--audio auto|on|none] [--clipboard on|off]]\n"
                  "No arguments: connection and security settings. Address alone: plaintext on default ports.");
        return 0;
    }
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data)) return 1;
    Settings settings;
    bool gui = argc == 1;
    if (gui) {
        DWORD ids[2];
        // Hide only a private console. Keep its descriptors valid for logging
        // and leave a calling terminal and its redirected output untouched.
        if (GetConsoleProcessList(ids, 2) == 1) {
            if (HWND console = GetConsoleWindow()) ShowWindow(console, SW_HIDE);
        }
        if (_fileno(stdout) < 0) std::freopen("NUL", "w", stdout);
        if (_fileno(stderr) < 0) std::freopen("NUL", "w", stderr);
        std::setvbuf(stdout, nullptr, _IONBF, 0);
        std::setvbuf(stderr, nullptr, _IONBF, 0);
    } else {
        for (int i = 2; i < argc; i += 2) {
            if (i + 1 >= argc) return 2;
            const std::string_view option(argv[i]), value(argv[i + 1]);
            if (option == "--session-fps" || option == "--link") {
                uint32_t number = 0;
                auto end = value.data() + value.size();
                auto parsed = std::from_chars(value.data(), end, number);
                if (parsed.ec != std::errc{} || parsed.ptr != end || !number) return 2;
                if (option == "--link") settings.link = number;
                else if (number <= WD_MAX_SESSION_FPS) settings.fps = uint16_t(number);
                else return 2;
            } else if (option == "--clipboard") {
                if (value != "on" && value != "off") return 2;
                settings.clipboard = value == "on";
            } else if (option == "--audio") {
                if (value == "auto") settings.audio = AudioMode::Auto;
                else if (value == "on") settings.audio = AudioMode::On;
                else if (value == "none") settings.audio = AudioMode::None;
                else return 2;
            } else if (option == "--video-mode") {
                if (value == "auto") settings.videoMode = WD_VIDEO_MODE_AUTO;
                else if (value == "off") settings.videoMode = WD_VIDEO_MODE_OFF;
                else if (value == "force") settings.videoMode = WD_VIDEO_MODE_FORCE;
                else return 2;
            } else if (option == "--video-codec") {
                if (value == "auto") settings.videoCodec = WD_VIDEO_CODEC_MASK;
                else if (value == "h264") settings.videoCodec = WD_VIDEO_CODEC_H264;
                else if (value == "h265") settings.videoCodec = WD_VIDEO_CODEC_H265;
                else if (value == "av1") settings.videoCodec = WD_VIDEO_CODEC_AV1;
                else return 2;
            } else if (option == "--tile-transport") {
                if (value == "auto") settings.tileTransport = WD_TILE_AUTO;
                else if (value == "tcp") settings.tileTransport = WD_TILE_TCP;
                else if (value == "udp") settings.tileTransport = WD_TILE_UDP;
                else return 2;
            } else return 2;
        }
        if (std::strlen(argv[1]) >= sizeof(settings.address)) return 2;
        std::memcpy(settings.address, argv[1], std::strlen(argv[1]) + 1);
    }
    int status = 0;
    for (;;) {
        if (gui) {
            INT_PTR action = DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(ID_CONNECT), nullptr,
                                            launcher, reinterpret_cast<LPARAM>(&settings));
            if (action != IDOK) {
                status = action == -1 ? 1 : 0;
                break;
            }
        }
        SessionLog log;
        try {
            if (settings.logging) log.open();
            run(settings);
            SDL_Quit();
            if (settings.logging) std::puts("Viewer closed.");
            break;
        } catch (const std::exception& error) {
            settings.clear();
            SDL_Quit();
            std::fprintf(stderr, "WayDisplay: %s\n", error.what());
            if (gui) {
                MessageBoxA(nullptr, error.what(), "WayDisplay connection failed", MB_ICONERROR);
                continue;
            }
            status = 1;
            break;
        }
    }
    WSACleanup();
    return status;
}
