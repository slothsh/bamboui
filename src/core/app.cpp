// Copyright 2026 BamboUI Contributors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.
//
// SPDX-License-Identifier: Apache-2.0

#include <bamboo/core/app.hpp>

#include <bamboo/anim/CssEffect.hpp>
#include <bamboo/anim/CssEvents.hpp>
#include <bamboo/anim/CssLayout.hpp>
#include <bamboo/anim/CssTimeline.hpp>
#include <bamboo/anim/CssTransitionRuntime.hpp>
#include <bamboo/anim/Flip.hpp>
#include <bamboo/core/bench.hpp>
#include <bamboo/core/dragdrop.hpp>
#include <bamboo/core/log.hpp>
#include <bamboo/core/shortcuts.hpp>
#include <bamboo/components/shader_surface/ShaderSurfaceLibrary.hpp>
#include <bamboo/effects/PostEffectLibrary.hpp>
#include <bamboo/scene3d/SceneLibrary.hpp>
#include <bamboo/canvas/CanvasPreset.hpp>
#include <bamboo/devtools/devtools.hpp>
#include <bamboo/ime/ImeConfig.hpp>
#include <bamboo/ime/ImeKeyMap.hpp>
#include <bamboo/ime/ImeService.hpp>
#include <bamboo/ime/ImeText.hpp>
#include <bamboo/platform/desktop/AppIdentity.hpp>
#include <bamboo/platform/desktop/Backend.hpp>
#include <bamboo/platform/desktop/IconTheme.hpp>
#include <bamboo/ui/paint_visibility.hpp>
#include <bamboo/ui/signal.hpp>

#include "../component/watch.hpp"
#include "../devtools/inspector.hpp"
#include "../gpu/dawn/context.hpp"
#include "../hot/supervisor.hpp"
#include "../input/input.hpp"
#include "../layout/layout.hpp"
#include "bindings.hpp"
#include "retained.hpp"
#include "wait_pacer.hpp"
#include "window_metrics.hpp"
#include "../render/renderer.hpp"
#include "../text/text_internal.hpp"
#if defined(__linux__) && defined(BAMBOO_HAVE_GIO)
#include "../platform/linux/file_portal.hpp"
#endif
#if defined(BAMBOO_GLFW_WAYLAND_SHELL)
#include "../platform/linux/glfw_wayland_shell.h"
#endif

#if defined(__linux__)
#define GLFW_EXPOSE_NATIVE_X11 1
#include "../platform/linux/x11_cpu_present.hpp"
#endif
#if defined(_WIN32)
#define GLFW_EXPOSE_NATIVE_WIN32 1
#endif
#include <GLFW/glfw3.h>
#include <unordered_map>
#if defined(__linux__) || defined(_WIN32)
#include <GLFW/glfw3native.h>
// Xlib defines `None` as a macro (0L), which collides with hot::Key::None
// when this TU uses it below. Nothing in this file needs the macro.
#undef None
#endif
#if defined(_WIN32)
#include <commctrl.h>
#include <dwmapi.h>
#include <windowsx.h>
#include "../platform/desktop/win32_cpu_present.hpp"
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "dwmapi.lib")
#endif

#if defined(__linux__)
#include <dlfcn.h>
#include <X11/extensions/XInput2.h>
#endif
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <optional>
#include <semaphore>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>


namespace {
std::atomic<bool> g_external_dawn_wake{false};
} // namespace

extern "C" void bamboo_external_dawn_wake_main_loop() {
    g_external_dawn_wake.store(true, std::memory_order_release);
    glfwPostEmptyEvent();
}

namespace bamboo {

namespace {
#if defined(_WIN32)
// Post-frame keyboard-layout warm-up: MapVirtualKeyEx/ToUnicodeEx for the
// printable VK range primes the Win32 keyboard translation tables on a helper
// thread so the first WM_CHAR/WM_KEYDOWN after uncloaking is not delayed.
void warm_win32_keyboard_layout(HWND hwnd) {
    DWORD thread_id = 0;
    HKL layout = hwnd ? GetKeyboardLayout(::GetWindowThreadProcessId(hwnd, &thread_id))
                      : GetKeyboardLayout(0);
    if (!layout) layout = GetKeyboardLayout(0);
    std::thread([layout]() {
        BYTE state[256] = {};
        WCHAR buffer[8];
        for (UINT vk = 0x20; vk <= 0x5A; ++vk) {
            const UINT scan = ::MapVirtualKeyExW(vk, MAPVK_VK_TO_VSC, layout);
            if (scan != 0) {
                (void)::ToUnicodeEx(vk, scan, state, buffer, 8, 0, layout);
            }
        }
    }).detach();
}
#endif


int glfw_size_limit(int value) {
    return value > 0 ? value : GLFW_DONT_CARE;
}

// Single place that translates bamboo's 0 = "no limit" convention to GLFW's
// GLFW_DONT_CARE and forwards the limits to the native window/WM.
void apply_window_size_limits(GLFWwindow* window, const WindowSizeLimits& limits) {
    if (!window) return;
    const WindowSizeLimits n = limits.normalized();
    glfwSetWindowSizeLimits(window, glfw_size_limit(n.min_width),
                            glfw_size_limit(n.min_height), glfw_size_limit(n.max_width),
                            glfw_size_limit(n.max_height));
}

std::function<void()> g_signal_hook;
std::function<void(const SignalBase*)> g_signal_source_hook;
const void* g_signal_hook_owner = nullptr;
bool g_signal_hook_installed = false;

// Time zero for the whole process, not just App::run(). An app can do work in
// main() before it asks for a window (theme/extension loading, for instance);
// that time is part of what the user waits for, so the first-frame log has to
// include it. Static initialization happens before main() on every platform we
// build for, and is close enough to process start for this measurement.
const auto g_process_start = std::chrono::steady_clock::now();

// Process CPU time for the BAMBOO_FRAME_LOG / FPS trace output.
double process_cpu_seconds() {
#if defined(_WIN32)
    FILETIME creation{}, exit_time{}, kernel{}, user{};
    if (GetProcessTimes(GetCurrentProcess(), &creation, &exit_time, &kernel, &user)) {
        const uint64_t k = (uint64_t(kernel.dwHighDateTime) << 32) | kernel.dwLowDateTime;
        const uint64_t u = (uint64_t(user.dwHighDateTime) << 32) | user.dwLowDateTime;
        return double(k + u) * 1e-7; // 100 ns ticks -> seconds
    }
    return 0.0;
#else
    struct timespec ts {};
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return double(ts.tv_sec) + double(ts.tv_nsec) * 1e-9;
#endif
}

// GLFW 3.4 adds diagonal resize cursors; define the values so it still
// compiles on GLFW 3.3 (creation returns null -> fallback below).
#ifndef GLFW_RESIZE_NWSE_CURSOR
#define GLFW_RESIZE_NWSE_CURSOR 0x00036007
#endif
#ifndef GLFW_RESIZE_NESW_CURSOR
#define GLFW_RESIZE_NESW_CURSOR 0x00036008
#endif
} // namespace

namespace {

// glfwCreateStandardCursor asks Xcursor for the desktop icon theme, which on
// GLib desktops spawns `gsettings get ... icon-theme`. Creating all seven at
// startup put a subprocess on the critical path even for windows that never
// show a non-default cursor. Create each one on its first use instead.
GLFWcursor* standard_cursor(GLFWcursor*& slot, int shape) {
    if (!slot) slot = glfwCreateStandardCursor(shape);
    return slot;
}

} // namespace

void SignalHook::install(std::function<void()> fn) {
    g_signal_hook_owner = nullptr;
    g_signal_hook_installed = bool(fn);
    g_signal_hook = std::move(fn);
}
bool SignalHook::install_for(const void* owner, std::function<void()> fn) {
    if (g_signal_hook_installed) return false;
    g_signal_hook_owner = owner;
    g_signal_hook_installed = bool(fn);
    g_signal_hook = std::move(fn);
    return true;
}
void SignalHook::clear_if(const void* owner) {
    if (g_signal_hook_owner != owner) return;
    g_signal_hook_owner = nullptr;
    g_signal_hook_installed = false;
    g_signal_hook = {};
}
void SignalHook::install_source(std::function<void(const SignalBase*)> fn) {
    g_signal_source_hook = std::move(fn);
}
void SignalHook::notify() {
    if (g_signal_hook) g_signal_hook();
}
void SignalHook::notify(const SignalBase* source) {
    if (g_signal_source_hook) {
        g_signal_source_hook(source);
    } else if (g_signal_hook) {
        g_signal_hook();
    }
}

namespace {

// Text covered by a (possibly multi-node) selection, in document order.
std::string extract_selection_text(const Frame& frame, const TextSelection& sel);

struct AppState final : Ui {
    Frame frame;
    // CSS general transitions and FLIP layout transitions (opt-in per node).
    anim::CssTransitionRuntime m_transitions;
    FlipTracker m_flip;
    ComponentRegistry m_components;
    ManifestWatcher m_manifests;
    gpu::Context m_gpu;
    render::Renderer m_renderer;
    GLFWwindow* m_window = nullptr;
    GLFWcursor* m_hand_cursor = nullptr;
    GLFWcursor* m_ibeam_cursor = nullptr;
    GLFWcursor* m_resize_h_cursor = nullptr;
    GLFWcursor* m_resize_v_cursor = nullptr;
    GLFWcursor* m_resize_nwse_cursor = nullptr;
    GLFWcursor* m_resize_nesw_cursor = nullptr;
    GLFWcursor* m_crosshair_cursor = nullptr;
    int m_cursor_kind = -1; // 0 arrow, 1 hand, 2 I-beam, 3 resize-h, 4 resize-v, 5 crosshair, 6 nwse, 7 nesw, 8 hidden
    bool m_cursor_hidden = false;
    std::function<Element(Ui&)> m_build;
    // Paint-only frame hook and its key index, refreshed on every rebuild.
    std::function<void()> m_paint_update;
    std::map<std::string, NodeId, std::less<>> m_key_index;
    // Retained scene + live bindings: the default automatic update path.
    retained::RetainedScene m_retained;
    retained::PaintAudit m_paint_audit;
    bindings::BindingEngine m_bindings;
    std::vector<const SignalBase*> m_pending_signals;
    std::vector<std::string> m_pending_state_keys;
    bool m_pending_all_bindings = false;
    bool m_has_explicit_damage = false;
    bool m_explicit_damage_full = false;
    std::vector<Rect> m_explicit_damage;
    bool m_binding_layout_repaint = false;
    // First-frame phase timings (ms). Printed once, when the window is shown.
    struct StartupPhases {
        double glfw = 0.0;
        double text = 0.0;
        double components = 0.0;
        double build = 0.0;
        double layout = 0.0;
        double gpu = 0.0;
        double gpu_device = 0.0; // overlapped with the build, informational
        double surface = 0.0;
        double renderer = 0.0;
        double draw = 0.0;
        double gpu_wait = 0.0;
        double present = 0.0;
        double ime = 0.0;
        double show = 0.0;
        double cpu_first = 0.0;
        double cpu_paint = 0.0;
        double cpu_raster = 0.0;
        double cpu_present = 0.0;
        bool cpu_first_used = false;
        // Absolute marks in ms from process start so loader, worker and
        // UI-thread work line up in one timeline.
        struct Marks {
            double entry = 0.0;
            double worker_start = 0.0;
            double glfw_init = 0.0;
            double window_created = 0.0;
            double text = 0.0;
            double components = 0.0;
            double ime_start_begin = 0.0;
            double ime_start_end = 0.0;
            double build = 0.0;
            double layout = 0.0;
            double gpu_wait_begin = 0.0;
            double gpu_wait_end = 0.0;
            double draw_begin = 0.0;
            double draw_end = 0.0;
            double present = 0.0;
            double show_begin = 0.0;
            double show_end = 0.0;
            double after_present = 0.0;
        } marks;
    } m_startup;
    double m_last_present_ms = 0.0;
    uint64_t m_cpu_bg_pixmap = 0;
#if defined(_WIN32)
    bool m_win32_cloaked = false;
    bool m_win32_window_shown = false;
#endif
    // Present only when the app was built as a reloadable module.
    std::unique_ptr<hot::Supervisor> m_hot;

    // Window values the app module asks for, plus the last ones the host
    // applied. A reload only touches the window when the app actually changed
    // something, so a manual resize is never undone by an unrelated edit.
    struct AppliedWindow {
        std::string title{};
        int width = 0;
        int height = 0;
        WindowSizeLimits size_limits{};
    } m_applied_window;

    // Effective window size constraints. The single source of truth for the
    // native window hints and the manual/frameless resize clamp.
    WindowSizeLimits m_window_size_limits = WindowSizeLimits::defaults();

    // Editable buffer model shared with the IME helper layer (text, caret,
    // overwrite, undo/redo history, preedit). Selection lives in Frame.
    using EditState = ime::ImeEditableState;
    std::map<std::string, EditState, std::less<>> m_edits;
    std::string m_focused_edit{};
    // Host IME service (backend, composition state, app callbacks).
    ime::ImeService m_ime{};
    bool m_window_focused = true;
    bool m_ime_context_dirty = true;
    // Edit key the app asked to focus on the next frame (Ui::focus_edit).
    std::string m_focus_request{};
    // Focused custom surface (Element::focusable), resolved by key across
    // rebuilds exactly like edit focus. Empty key means no surface focus.
    NodeId m_focused_surface = kInvalidNode;
    std::string m_focused_surface_key{};
    std::string m_surface_focus_request{};
    // Application-level key hooks registered through Ui. They run in id order
    // (registration order) before every other keyboard consumer.
    std::map<GlobalKeyHandlerId, GlobalKeyHandler> m_global_key_handlers{};
    GlobalKeyHandlerId m_next_global_key_handler = 1;
    // A captured key asked BamboUI to drop the char events it produces. The
    // flag survives until the next key event decides the text phase again.
    bool m_suppress_char = false;
    // Surface node currently capturing the pointer (press..release), by id
    // plus key so a rebuild mid-drag can re-resolve it.
    NodeId m_pointer_surface = kInvalidNode;
    std::string m_pointer_surface_key{};
    NodeId m_focused_node = kInvalidNode;
    double m_caret_blink_start = 0.0;

    struct ResizeState {
        float width = 0.0f;
        float height = 0.0f;
    };
    std::map<std::string, ResizeState, std::less<>> m_resizes;
    std::map<std::string, float, std::less<>> m_splits;

    [[nodiscard]] std::map<std::string, float, std::less<>> get_splits() const override {
        return m_splits;
    }
    void set_splits(const std::map<std::string, float, std::less<>>& v) override {
        m_splits = v;
    }
    float scroll_offset(std::string_view key) override {
        auto it = m_scroll_offsets.find(std::string(key));
        return it == m_scroll_offsets.end() ? 0.0f : it->second;
    }
    float scroll_offset_x(std::string_view key) override {
        auto it = m_scroll_offsets_x.find(std::string(key));
        return it == m_scroll_offsets_x.end() ? 0.0f : it->second;
    }
    float scroll_max(std::string_view key) override {
        if (frame.root() == kInvalidNode) return 0.0f;
        for (NodeId id = 0; id < NodeId(frame.node_count()); ++id) {
            const Node& node = frame.node(id);
            if (node.style.scroll.enabled && node.scroll_key == key) {
                return node.scroll_max;
            }
        }
        return 0.0f;
    }
    void scroll_to_bottom(std::string_view key) override {
        if (key.empty()) return;
        m_scroll_bottom_requests.emplace_back(key);
        m_dirty = true;
    }
    void set_scroll_offset(std::string_view key, float y) override {
        const std::string k(key);
        float applied = y;
        // Apply to the live viewport immediately (rect shift + on_scroll
        // followers) so callers like minimap drag/wheel and reveal can move
        // the content without scheduling a full tree rebuild.
        if (frame.root() != kInvalidNode && !key.empty()) {
            for (NodeId id = 0; id < NodeId(frame.node_count()); ++id) {
                Node& node = frame.node(id);
                if (!node.style.scroll.enabled || node.scroll_key != key) continue;
                layout::set_scroll_offset(frame, id, y, node.scroll_offset_x);
                node.scroll_target = node.scroll_offset;
                node.scroll_animating = false;
                applied = node.scroll_offset;
                if (node.virtualized && node.virtual_row_height > 0.0f &&
                    !node.scroll_key.empty()) {
                    const auto built_it = m_virtual_built.find(node.scroll_key);
                    const float built = built_it == m_virtual_built.end()
                                            ? 0.0f
                                            : built_it->second;
                    const float span = node.virtual_row_height *
                        (node.virtual_overscan_rows > 0.0f
                             ? node.virtual_overscan_rows
                             : 12.0f);
                    if (std::abs(node.scroll_offset - built) > span) {
                        m_dirty = true;
                        m_scroll_window_changed = true;
                    }
                }
                break;
            }
        }
        m_scroll_offsets[k] = applied;
        m_scroll_targets[k] = applied;
        m_ime_context_dirty = true;
        const double now = glfwGetTime();
        if (m_scroll_next_time <= 0.0 || m_scroll_last_time <= 0.0) {
            m_scroll_last_time = now - m_refresh_interval;
        }
        m_scroll_next_time = now;
        m_scroll_active = true;
        m_needs_render = true;
    }
    void set_scroll_offset_x(std::string_view key, float x) override {
        const std::string k(key);
        float applied = x;
        if (frame.root() != kInvalidNode && !key.empty()) {
            for (NodeId id = 0; id < NodeId(frame.node_count()); ++id) {
                Node& node = frame.node(id);
                if (!node.style.scroll.enabled || node.scroll_key != key) continue;
                layout::set_scroll_offset(frame, id, node.scroll_offset, x);
                node.scroll_target_x = node.scroll_offset_x;
                node.scroll_animating_x = false;
                applied = node.scroll_offset_x;
                break;
            }
        }
        m_scroll_offsets_x[k] = applied;
        m_scroll_targets_x[k] = applied;
        m_ime_context_dirty = true;
        const double now = glfwGetTime();
        if (m_scroll_next_time <= 0.0 || m_scroll_last_time <= 0.0) {
            m_scroll_last_time = now - m_refresh_interval;
        }
        m_scroll_next_time = now;
        m_scroll_active = true;
        m_needs_render = true;
    }
    bool scroll_into_view(std::string_view key, float margin) override {
        if (key.empty() || frame.root() == kInvalidNode) return false;
        NodeId target = kInvalidNode;
        for (NodeId i = 0; i < NodeId(frame.node_count()); ++i) {
            if (frame.node(i).key == key) {
                target = i;
                break;
            }
        }
        if (target == kInvalidNode) return false;
        for (NodeId cur = frame.node(target).parent; cur != kInvalidNode;
             cur = frame.node(cur).parent) {
            Node& vp = frame.node(cur);
            if (!vp.style.scroll.enabled || vp.scroll_max <= 0.0f || vp.scroll_key.empty()) {
                continue;
            }
            const float top = vp.rect.y + vp.style.padding.top + vp.style.border_width;
            const float delta = frame.node(target).rect.y - top - margin;
            vp.scroll_target = std::clamp(vp.scroll_offset + delta, 0.0f, vp.scroll_max);
            vp.scroll_animating = vp.scroll_target != vp.scroll_offset;
            m_scroll_targets[vp.scroll_key] = vp.scroll_target;
            if (vp.scroll_animating) m_scroll_active = true;
            m_needs_render = true;
            return true;
        }
        return false;
    }

    NodeId m_splitter_node = kInvalidNode;
    NodeId m_resize_grip_node = kInvalidNode;
    NodeId m_resize_target_node = kInvalidNode;
    float m_resize_start_x = 0.0f;
    float m_resize_start_y = 0.0f;
    float m_resize_start_w = 0.0f;
    float m_resize_start_h = 0.0f;

    struct SplitterDrag {
        bool valid = false;
        NodeId before = kInvalidNode;
        NodeId after = kInvalidNode;
        float total = 0.0f;
        float gap = 0.0f;
        float origin = 0.0f;
        float bar = 0.0f;
        float min_a = 0.0f;
        float min_b = 0.0f;
        bool row = true;
    };
    SplitterDrag m_splitter_drag;

    struct OverlayState {
        bool visible = false;
        std::string component{};
        Props props{};
        float x = 0.0f;
        float y = 0.0f;
    };
    OverlayState m_overlay;

    struct ScheduledCallback {
        uint64_t id = 0;
        double deadline = 0.0;
        std::function<void()> callback{};
    };
    std::vector<ScheduledCallback> m_scheduled;
    uint64_t m_next_scheduled = 1;

    uint64_t schedule_after(float seconds, std::function<void()> callback) override {
        const uint64_t id = m_next_scheduled++;
        m_scheduled.push_back(
            ScheduledCallback{id, glfwGetTime() + std::max(0.0, double(seconds)),
                              std::move(callback)});
        return id;
    }

    void cancel_scheduled(uint64_t id) override {
        m_scheduled.erase(std::remove_if(m_scheduled.begin(), m_scheduled.end(),
                                         [id](const ScheduledCallback& timer) {
                                             return timer.id == id;
                                         }),
                          m_scheduled.end());
    }

    void window_minimize() override { if (m_window) glfwIconifyWindow(m_window); }
    void window_maximize() override {
        if (!m_window) return;
        if (glfwGetWindowAttrib(m_window, GLFW_MAXIMIZED)) glfwRestoreWindow(m_window);
        else glfwMaximizeWindow(m_window);
    }
    void window_restore() override { if (m_window) glfwRestoreWindow(m_window); }
    void window_close() override { if (m_window) glfwSetWindowShouldClose(m_window, GLFW_TRUE); }
#if defined(__linux__)
    // libbamboo does not link libX11 (the vendored GLFW dlopens it
    // RTLD_LOCAL), so plain RTLD_DEFAULT lookups for Xlib symbols miss.
    // Open the library on first use and resolve from its handle instead.
    static void* x11_symbol(const char* name) {
        static void* handle = [] {
            void* h = dlopen("libX11.so.6", RTLD_NOW | RTLD_GLOBAL);
            if (!h) h = dlopen("libX11.so", RTLD_NOW | RTLD_GLOBAL);
            return h;
        }();
        void* fn = handle ? dlsym(handle, name) : nullptr;
        return fn ? fn : dlsym(RTLD_DEFAULT, name);
    }

    // Absolute root pointer position via XQueryPointer. Reports the real
    // device even while the WM holds a grab (client coords then lag), and
    // the button mask still sees the release the WM consumed.
    bool x11_pointer_at(int& root_x, int& root_y, unsigned int& mask) const {
        if (!m_x11_display) return false;
        using QueryFn = int (*)(void*, unsigned long, unsigned long*, unsigned long*,
                                int*, int*, int*, int*, unsigned int*);
        using RootFn = unsigned long (*)(void*);
        static QueryFn query =
            reinterpret_cast<QueryFn>(x11_symbol("XQueryPointer"));
        static RootFn root_fn =
            reinterpret_cast<RootFn>(x11_symbol("XDefaultRootWindow"));
        if (!query || !root_fn) return false;
        unsigned long root = 0;
        unsigned long child = 0;
        int rx = 0, ry = 0, cx = 0, cy = 0;
        unsigned int m = 0;
        if (!query(m_x11_display, root_fn(m_x11_display), &root, &child, &rx, &ry,
                   &cx, &cy, &m)) {
            return false;
        }
        root_x = rx;
        root_y = ry;
        mask = m;
        return true;
    }

    // XI2 raw button presses on a private second connection: GLFW does not
    // expose X event timestamps, and Mutter validates _NET_WM_MOVERESIZE
    // against the press time it recorded for the window, so CurrentTime (0)
    // is dropped as ancient. Raw events arrive regardless of grabs or event
    // masks. Pumped from the loop top; never touches GLFW's own queue.
    void pump_xi_events() {
        using OpenFn = void* (*)(const char*);
        using QueryExtFn = int (*)(void*, const char*, int*, int*, int*);
        using SelectFn = int (*)(void*, unsigned long, XIEventMask*, int);
        using QueryVerFn = int (*)(void*, int*, int*);
        using RootFn = unsigned long (*)(void*);
        static OpenFn open_display =
            reinterpret_cast<OpenFn>(x11_symbol("XOpenDisplay"));
        static QueryExtFn query_ext =
            reinterpret_cast<QueryExtFn>(x11_symbol("XQueryExtension"));
        static RootFn root_fn =
            reinterpret_cast<RootFn>(x11_symbol("XDefaultRootWindow"));
        static int xi_opcode = -1;
        static bool tried = false;
        if (!m_x11_display) return;
        if (!tried) {
            tried = true;
            void* xi = dlopen("libXi.so.6", RTLD_NOW | RTLD_LOCAL);
            if (!xi) xi = dlopen("libXi.so", RTLD_NOW | RTLD_LOCAL);
            auto* select_events =
                xi ? reinterpret_cast<SelectFn>(dlsym(xi, "XISelectEvents")) : nullptr;
            auto* query_version =
                xi ? reinterpret_cast<QueryVerFn>(dlsym(xi, "XIQueryVersion")) : nullptr;
            if (!open_display || !query_ext || !root_fn || !select_events) return;
            m_xi_display = open_display(nullptr);
            if (!m_xi_display) return;
            int opcode = 0, first_event = 0, first_error = 0;
            if (!query_ext(m_xi_display, "XInputExtension", &opcode, &first_event,
                           &first_error) ||
                !opcode) {
                return;
            }
            xi_opcode = opcode;
            if (query_version) {
                int major = 2, minor = 2;
                query_version(m_xi_display, &major, &minor);
            }
            XIEventMask mask{};
            mask.deviceid = XIAllMasterDevices;
            mask.mask_len = (XI_LASTEVENT + 7) / 8;
            mask.mask = (unsigned char*)std::calloc(mask.mask_len, 1);
            if (!mask.mask) return;
            XISetMask(mask.mask, XI_RawButtonPress);
            select_events(m_xi_display, root_fn(m_xi_display), &mask, 1);
            std::free(mask.mask);
            if (std::getenv("BAMBOO_DRAG_TRACE")) {
                std::fprintf(stderr, "[drag] xi raw press pump ready opcode=%d\n", xi_opcode);
            }
        }
        if (!m_xi_display || xi_opcode < 0) return;
        using PendingFn = int (*)(void*);
        using NextFn = void (*)(void*, void*);
        using GetDataFn = int (*)(void*, void*);
        using FreeDataFn = void (*)(void*, void*);
        static PendingFn pending =
            reinterpret_cast<PendingFn>(x11_symbol("XPending"));
        static NextFn next_event =
            reinterpret_cast<NextFn>(x11_symbol("XNextEvent"));
        static GetDataFn get_data =
            reinterpret_cast<GetDataFn>(x11_symbol("XGetEventData"));
        static FreeDataFn free_data =
            reinterpret_cast<FreeDataFn>(x11_symbol("XFreeEventData"));
        if (!pending || !next_event) return;
        while (pending(m_xi_display) > 0) {
            XEvent ev{};
            next_event(m_xi_display, &ev);
            if (ev.type != GenericEvent || ev.xcookie.extension != xi_opcode ||
                ev.xcookie.evtype != XI_RawButtonPress) {
                continue;
            }
            if (!get_data || !get_data(m_xi_display, &ev.xcookie)) continue;
            const auto* raw = reinterpret_cast<const XIRawEvent*>(ev.xcookie.data);
            if (raw && raw->detail == 1) m_drag_press_time = raw->time;
            if (free_data) free_data(m_xi_display, &ev.xcookie);
        }
    }

    // Ask the WM to move/resize interactively (_NET_WM_MOVERESIZE, EWMH):
    // direction 8 = move, 0..7 = resize edges. Returns false when X11 or the
    // message path is unavailable, so callers keep their manual gesture.
    bool send_wm_moveresize(int direction, int button, int root_x, int root_y) {
        if (!m_x11_display || !m_x11_window) return false;
        using AtomFn = unsigned long (*)(void*, const char*, int);
        using SendFn = int (*)(void*, unsigned long, int, long, void*);
        using RootFn = unsigned long (*)(void*);
        using FlushFn = int (*)(void*);
        using UngrabFn = int (*)(void*, unsigned long);
        static AtomFn intern =
            reinterpret_cast<AtomFn>(x11_symbol("XInternAtom"));
        static SendFn send_event =
            reinterpret_cast<SendFn>(x11_symbol("XSendEvent"));
        static RootFn root_fn =
            reinterpret_cast<RootFn>(x11_symbol("XDefaultRootWindow"));
        static FlushFn flush =
            reinterpret_cast<FlushFn>(x11_symbol("XFlush"));
        static UngrabFn ungrab_pointer =
            reinterpret_cast<UngrabFn>(x11_symbol("XUngrabPointer"));
        if (std::getenv("BAMBOO_DRAG_TRACE")) {
            std::fprintf(stderr, "[drag] moveresize rsrc display=%p win=%llu intern=%p send=%p root=%p flush=%p\n",
                         m_x11_display, (unsigned long long)m_x11_window,
                         (void*)intern, (void*)send_event, (void*)root_fn, (void*)flush);
        }
        if (!intern || !send_event || !root_fn) return false;
        const unsigned long type =
            intern(m_x11_display, "_NET_WM_MOVERESIZE", 0);
        if (!type) return false;
        XEvent event{};
        event.xclient.type = ClientMessage;
        event.xclient.window = static_cast<Window>(m_x11_window);
        event.xclient.message_type = static_cast<Atom>(type);
        event.xclient.format = 32;
        event.xclient.data.l[0] = root_x;
        event.xclient.data.l[1] = root_y;
        event.xclient.data.l[2] = direction;
        event.xclient.data.l[3] = button;
        // GLFW does not expose the press event time and CurrentTime (0)
        // reads as ancient to Mutter, which then drops the request: stamp
        // it with the raw XI2 press time recorded by pump_xi_events().
        pump_xi_events();
        const unsigned long stamp = m_drag_press_time;
        event.xclient.data.l[4] = (long)(stamp ? stamp : CurrentTime);
        // A ButtonPress arms an implicit pointer grab for this client that
        // lasts until release. While it is held the WM cannot take the drag
        // (Mutter then ignores the request and only the constrained manual
        // fallback works: no snapping, tiling or moving past screen edges).
        // Release it first, exactly like winit's drag_initiate does.
        if (ungrab_pointer) {
            ungrab_pointer(m_x11_display, 0 /* CurrentTime */);
            if (flush) flush(m_x11_display);
        }
        const int ok = send_event(m_x11_display, root_fn(m_x11_display), 0,
                                  SubstructureNotifyMask | SubstructureRedirectMask,
                                  &event);
        if (std::getenv("BAMBOO_DRAG_TRACE")) {
            std::fprintf(stderr, "[drag] moveresize type=%lu root=%lu stamp=%lu ok=%d\n", type,
                         root_fn(m_x11_display), stamp, ok);
        }
        if (ok && flush) flush(m_x11_display);
        return ok != 0;
    }
#endif

    void window_start_drag() override {
        if (!m_window) return;
        if (m_wayland) {
            // The compositor owns the whole gesture and its release never
            // reaches this window, so nothing may stay latched here.
#if defined(BAMBOO_GLFW_WAYLAND_SHELL)
            if (bamboo_glfw_wayland_start_move(m_window)) {
                m_drag.reset();
                m_pressed = false;
            }
#endif
            return;
        }
        int wx = 0, wy = 0;
        glfwGetWindowPos(m_window, &wx, &wy);
        double cx = 0.0, cy = 0.0;
        glfwGetCursorPos(m_window, &cx, &cy);
        double root_x = (double)wx + cx;
        double root_y = (double)wy + cy;
#if defined(__linux__)
        int qx = 0, qy = 0;
        unsigned int qmask = 0;
        if (x11_pointer_at(qx, qy, qmask)) {
            root_x = (double)qx;
            root_y = (double)qy;
        }
#endif
        m_drag_origin_x = wx;
        m_drag_origin_y = wy;
        m_drag_cursor_x = cx;
        m_drag_cursor_y = cy;
        m_drag_last_screen_x = root_x;
        m_drag_last_screen_y = root_y;
        m_drag_start_root_x = root_x;
        m_drag_start_root_y = root_y;
        m_drag_start_time = glfwGetTime();
        m_drag_wm_active = false;
        m_drag_unmax_restored = false;
        m_drag_wm_retries = 0;
#if defined(__linux__)
        // Let the WM own the move: Mutter and friends ignore client
        // XMoveWindow/glfwSetWindowPos requests for mapped windows, which is
        // why the window used to stay put while the cursor walked away. A WM
        // move also brings snapping, tiling and drag-to-maximize behaviour.
        // The poll loop falls back to absolute positioning if the WM never
        // acts on the message.
        m_drag_wm_active =
            send_wm_moveresize(8, 1, (int)std::lround(root_x), (int)std::lround(root_y));
#endif
        m_dragging = true;
        if (std::getenv("BAMBOO_DRAG_TRACE")) {
            std::fprintf(stderr, "[drag] start wm=%d root=(%.0f,%.0f) win=(%d,%d) maximized=%d\n",
                         int(m_drag_wm_active), root_x, root_y, wx, wy,
                         int(window_is_maximized()));
        }
    }
    // EWMH _NET_WM_MOVERESIZE direction for an edge bitmask
    // (1=top 2=bottom 4=left 8=right), counting clockwise from top-left.
    static int wm_resize_direction(int edges) {
        const bool top = (edges & 1) != 0;
        const bool bottom = (edges & 2) != 0;
        const bool left = (edges & 4) != 0;
        const bool right = (edges & 8) != 0;
        if (top && left) return 0;
        if (top && right) return 2;
        if (top) return 1;
        if (right && bottom) return 4;
        if (left && bottom) return 6;
        if (right) return 3;
        if (bottom) return 5;
        if (left) return 7;
        return 8;
    }

    // Absolute window geometry for a root-space resize pointer position,
    // always recomputed from the grab anchor (never accumulated per event).
    // Both minimum and maximum limits come from the same constraint object the
    // native window uses, so frameless resize cannot drift below/above them.
    void window_resize_target(double root_x, double root_y, int& new_x, int& new_y,
                              int& new_w, int& new_h) const {
        const double dx = root_x - m_window_resize_start_cursor_x;
        const double dy = root_y - m_window_resize_start_cursor_y;
        const int e = m_window_resize_edges_active;
        new_x = m_window_resize_start_x;
        new_y = m_window_resize_start_y;
        new_w = m_window_resize_start_w;
        new_h = m_window_resize_start_h;
        if (e & 8) new_w = m_window_resize_start_w + (int)std::lround(dx);
        if (e & 4) new_w = m_window_resize_start_w - (int)std::lround(dx);
        if (e & 2) new_h = m_window_resize_start_h + (int)std::lround(dy);
        if (e & 1) new_h = m_window_resize_start_h - (int)std::lround(dy);
        const WindowSize clamped =
            clamp_window_size(new_w, new_h, m_window_size_limits);
        new_w = clamped.width;
        new_h = clamped.height;
        // Dragging a left/top edge keeps the opposite edge fixed when the size
        // is clamped by either the minimum or the maximum.
        if (e & 4) new_x = m_window_resize_start_x + (m_window_resize_start_w - new_w);
        if (e & 1) new_y = m_window_resize_start_y + (m_window_resize_start_h - new_h);
    }

    [[nodiscard]] bool window_is_maximized() const override {
        return m_window && glfwGetWindowAttrib(m_window, GLFW_MAXIMIZED);
    }
    [[nodiscard]] bool window_native_titlebar() const override { return m_native_titlebar; }

    void set_window_size_limits(const WindowSizeLimits& limits) override {
        m_window_size_limits = limits.normalized();
        if (m_window) {
            apply_window_size_limits(m_window, m_window_size_limits);
            int w = 0, h = 0;
            glfwGetWindowSize(m_window, &w, &h);
            const WindowSize clamped =
                clamp_window_size(w, h, m_window_size_limits);
            if (clamped.width != w || clamped.height != h) {
                glfwSetWindowSize(m_window, clamped.width, clamped.height);
            }
        }
        m_resize = true;
        m_dirty = true;
        m_needs_render = true;
    }

    [[nodiscard]] WindowSizeLimits window_size_limits() const override {
        return m_window_size_limits;
    }

    void set_window_size(int width, int height) override {
        if (!m_window || width <= 0 || height <= 0) return;
        const WindowSize target =
            clamp_window_size(width, height, m_window_size_limits);
        int w = 0, h = 0;
        glfwGetWindowSize(m_window, &w, &h);
        if (target.width != w || target.height != h) {
            glfwSetWindowSize(m_window, target.width, target.height);
        }
        m_resize = true;
        m_dirty = true;
        m_needs_render = true;
    }

    bool m_dirty = true;
    bool m_needs_render = false;
    // Newly built nodes need one motion pass even between animation deadlines.
    bool m_motion_force = true;
    // Sparse sets of nodes that own a motion player / hover style; rebuilt
    // with the tree so per-frame advance never walks thousands of static nodes.
    std::vector<NodeId> m_motion_nodes;
    std::vector<NodeId> m_hover_nodes;
    std::unordered_map<NodeId, CssBasePaint> m_css_bases;
    bool m_window_shown = false;
    bool m_native_titlebar = true;
    bool m_dragging = false;
    int m_drag_origin_x = 0;
    // Window edge resize (frameless windows). Bitmask of edges currently under
    // the cursor / being dragged: 1=top 2=bottom 4=left 8=right.
    int m_window_resize_edges = 0;
    bool m_window_resizing = false;
    int m_window_resize_start_x = 0;
    int m_window_resize_start_y = 0;
    int m_window_resize_start_w = 0;
    int m_window_resize_start_h = 0;
    double m_window_resize_start_cursor_x = 0.0;
    double m_window_resize_start_cursor_y = 0.0;
    int m_window_resize_edges_active = 0;
    bool m_window_resize_wm_active = false; // WM owns this resize (_NET_WM_MOVERESIZE)
    double m_window_resize_start_time = 0.0;
    int m_drag_origin_y = 0;
    double m_drag_cursor_x = 0.0;
    double m_drag_cursor_y = 0.0;
    double m_drag_last_screen_x = 0.0;
    double m_drag_last_screen_y = 0.0;
    // Window-drag anchor: absolute root cursor at grab time. The manual
    // fallback positions from this anchor every poll, never incrementally.
    double m_drag_start_root_x = 0.0;
    double m_drag_start_root_y = 0.0;
    bool m_drag_wm_active = false; // WM owns the move (_NET_WM_MOVERESIZE)
    bool m_drag_unmax_restored = false; // manual fallback already restored once
    int m_drag_wm_retries = 0; // WM sometimes needs a resend before it takes the drag
    double m_drag_start_time = 0.0;
    // Live resize updates existing node sizes, then re-runs layout/draw only.
    // Rebuilding components on every pointer sample is what makes drags stutter.
    bool m_reflow = false;
    // Smooth scrolling: a wheel gesture sets a target and the loop eases the
    // viewport toward it without rebuilding or re-laying out the tree.
    bool m_scroll_active = false;
    // A virtualized viewport needs a rebuild when scrolling moves outside the
    // window it was built around. Regular scrolling defers pending rebuilds
    // until the glide settles so animation/streaming dirty flags can never
    // starve the wheel.
    bool m_scroll_window_changed = false;
    std::vector<std::string> m_scroll_bottom_requests;
    double m_scroll_last_time = 0.0;
    // Absolute clock time of the next smooth-scroll step. 0 = idle (the next
    // gesture steps immediately and starts a fresh display-rate schedule).
    double m_scroll_next_time = 0.0;
    // Middle-click autoscroll: press the middle button over any scroll
    // viewport, then move away from the anchor to scroll; the distance sets
    // the speed. Any click, Esc or the wheel cancels it.
    bool m_autoscroll_active = false;
    NodeId m_autoscroll_node = kInvalidNode;
    std::string m_autoscroll_scroll_key{};
    float m_autoscroll_anchor_x = 0.0f;
    float m_autoscroll_anchor_y = 0.0f;
    // Display refresh interval for the scroll loop: one eased step per
    // presented frame, like a vsync-locked renderer. Running the loop faster
    // than the panel only feeds Mailbox frames that get dropped (uneven steps).
    double m_refresh_interval = 1.0 / 60.0;
    bool m_resize = false;
    bool m_pressed = false;
    // Drag & drop gesture. It lives with the window, not the frame: the payload
    // is a set of keys, so a rebuild mid-drag neither cancels it nor needs the
    // old NodeIds.
    DragSession m_drag{};
    NodeId m_hover_node = kInvalidNode;
    // The node whose hover is fading out. Its transition keeps painting one
    // style even though the pointer already left it.
    NodeId m_hover_leave_node = kInvalidNode;
    NodeId m_drag_node = kInvalidNode;
    // Stable key of the active drag surface so a rebuild mid-drag can
    // re-resolve its node id (sliders and colour pickers write state while
    // dragging, which schedules the tree rebuild).
    std::string m_drag_node_key{};
    // Last left press that landed on a node with on_double_click; used to
    // detect the second press of a double-click without changing click/button
    // semantics for every other component.
    std::string m_last_click_key{};
    double m_last_click_time = 0.0;
    float m_last_click_x = 0.0f;
    float m_last_click_y = 0.0f;
    NodeId m_scrollbar_hover_node = kInvalidNode;
    NodeId m_scrollbar_x_hover_node = kInvalidNode;
    NodeId m_scroll_container_hover_node = kInvalidNode;
    NodeId m_scroll_drag_node = kInvalidNode;
    std::string m_scroll_drag_key{};
    std::map<std::string, float, std::less<>> m_scroll_offsets;
    std::map<std::string, float, std::less<>> m_scroll_offsets_x;
    // Where a smooth scroll is heading. Persisted with the offsets so a rebuild
    // in the middle of a gesture keeps gliding to the same place.
    std::map<std::string, float, std::less<>> m_scroll_targets;
    std::map<std::string, float, std::less<>> m_scroll_targets_x;
    // Offset a virtualized list was built around, so it rebuilds only when the
    // visible window would actually run out - not on every row boundary.
    std::map<std::string, float, std::less<>> m_virtual_built;
    float m_scroll_drag_y = 0.0f;
    float m_scroll_drag_offset = 0.0f;
    float m_scroll_drag_x = 0.0f;
    float m_scroll_drag_offset_x = 0.0f;
    bool m_scroll_drag_horizontal = false;
    float m_press_x = 0.0f;
    float m_press_y = 0.0f;
    bool m_selection_dragged = false;
    // Editable node the current press landed on: its release must not also
    // dispatch a click to whatever paints beneath the field.
    NodeId m_press_editable = kInvalidNode;
    float m_mouse_x = 0.0f;
    float m_mouse_y = 0.0f;
    bool m_pointer_inside = true;
    float m_scale = 1.0f;
    float m_logical_w = 0.0f;
    float m_logical_h = 0.0f;
    int m_fb_w = 0;
    int m_fb_h = 0;
    uint32_t m_generation = 0;
    uint64_t m_x11_window = 0;
    void* m_x11_display = nullptr; // null on Wayland
    bool m_wayland = false;
    void* m_xi_display = nullptr; // private 2nd X connection (XI2 raw press times)
    unsigned long m_drag_press_time = 0; // X server time of last raw left press
    desktop::AppIdentity m_identity{};
    desktop::AppIcon m_current_icon{};
    desktop::WindowHandle m_window_handle{};
    std::string m_desktop_backend{};
    std::thread::id m_ui_thread_id = std::this_thread::get_id();

    Theme& theme() override { return Theme::current(); }
    ComponentRegistry& components() override { return m_components; }
    [[nodiscard]] float scale() const override { return m_scale; }
    [[nodiscard]] float width() const override { return m_logical_w; }
    [[nodiscard]] float height() const override { return m_logical_h; }
    [[nodiscard]] PointerPosition pointer_position() const override {
        return {m_mouse_x, m_mouse_y, m_pointer_inside};
    }
    [[nodiscard]] int held_modifiers() const override {
        if (!m_window) return 0;
        const auto down = [this](int key) {
            return glfwGetKey(m_window, key) == GLFW_PRESS;
        };
        int mods = 0;
        if (down(GLFW_KEY_LEFT_SHIFT) || down(GLFW_KEY_RIGHT_SHIFT)) {
            mods |= int(KeyMod::Shift);
        }
        if (down(GLFW_KEY_LEFT_CONTROL) || down(GLFW_KEY_RIGHT_CONTROL)) {
            mods |= int(KeyMod::Control);
        }
        if (down(GLFW_KEY_LEFT_ALT) || down(GLFW_KEY_RIGHT_ALT)) {
            mods |= int(KeyMod::Alt);
        }
        if (down(GLFW_KEY_LEFT_SUPER) || down(GLFW_KEY_RIGHT_SUPER)) {
            mods |= int(KeyMod::Super);
        }
        return mods;
    }
    void request_repaint() override { m_dirty = true; }
    void request_paint() override { m_needs_render = true; }
    void set_paint_update(std::function<void()> update) override {
        m_paint_update = std::move(update);
    }
    void refresh_bindings() override { m_pending_all_bindings = true; }
    void queue_signal(const SignalBase* source) {
        if (m_bindings.has_signal(source)) {
            m_pending_signals.push_back(source);
        } else {
            m_dirty = true;
        }
    }
    void queue_state_key(std::string_view key) {
        if (m_bindings.has_state_key(key) && !this->state().read_in_build(key)) {
            m_pending_state_keys.emplace_back(key);
        } else {
            m_dirty = true;
        }
    }
    [[nodiscard]] Element find(std::string_view key) override {
        if (key.empty()) return {};
        const auto it = m_key_index.find(key);
        return it == m_key_index.end() ? Element{} : Element(it->second);
    }

    [[nodiscard]] ime::ImeService* ime() override { return &m_ime; }
    [[nodiscard]] const ime::ImeService* ime() const override { return &m_ime; }

    [[nodiscard]] unsigned long long x11_window() const override { return m_x11_window; }
    [[nodiscard]] void* x11_display() const override { return m_x11_display; }

    bool set_window_icon(const desktop::AppIcon& icon) override {
        if (std::this_thread::get_id() != m_ui_thread_id) {
            BAMBOO_WARN("set_window_icon: must be called on the UI thread");
            return false;
        }
        if (!m_window) return false;
        const desktop::BackendResult result =
            desktop::apply_window_icon(icon, m_window_handle);
        if (!result.ok) {
            if (result.supported) {
                BAMBOO_WARN("set_window_icon: %s", result.detail.c_str());
            }
            return false;
        }
        m_current_icon = icon;
        return true;
    }
    [[nodiscard]] const desktop::AppIcon* window_icon() const override {
        if (m_current_icon.bitmaps.empty() && m_current_icon.svg.empty() &&
            m_current_icon.symbolic_svg.empty()) {
            return nullptr;
        }
        return &m_current_icon;
    }
    [[nodiscard]] const desktop::AppIdentity* app_identity() const override {
        return m_identity.valid() ? &m_identity : nullptr;
    }
    [[nodiscard]] std::string_view desktop_backend_name() const override {
        return m_desktop_backend;
    }

    void focus_edit(std::string key) override {
        m_focus_request = std::move(key);
        m_dirty = true;
    }

    void request_focus(std::string key) override {
        m_surface_focus_request = std::move(key);
        m_dirty = true;
    }

    [[nodiscard]] bool surface_focused(std::string_view key) const override {
        return !m_focused_surface_key.empty() && m_focused_surface_key == key;
    }

    GlobalKeyHandlerId add_global_key_handler(GlobalKeyHandler handler) override {
        const GlobalKeyHandlerId id = m_next_global_key_handler++;
        m_global_key_handlers.emplace(id, std::move(handler));
        return id;
    }

    void remove_global_key_handler(GlobalKeyHandlerId id) override {
        m_global_key_handlers.erase(id);
    }

    [[nodiscard]] std::string_view focused_surface_key() const override {
        return m_focused_surface_key;
    }

    [[nodiscard]] bool text_input_focused() const override {
        return !m_focused_edit.empty();
    }

    [[nodiscard]] bool caret_visible() const override { return frame.caret_visible(); }

    std::optional<std::string> pick_file(std::string_view filter_name,
                                         std::string_view pattern) override {
#if defined(__linux__) && defined(BAMBOO_HAVE_GIO)
        return platform::linux_portal::pick_file(filter_name, pattern);
#else
        (void)filter_name;
        (void)pattern;
        return std::nullopt;
#endif
    }

    [[nodiscard]] std::string get_clipboard_text() const override {
        if (!m_window) return {};
        const char* text = glfwGetClipboardString(m_window);
        return text ? std::string(text) : std::string{};
    }

    [[nodiscard]] std::string selected_text() const override {
        return extract_selection_text(frame, frame.selection());
    }

    // Clipboard actions live out of line: they call the editing helpers that
    // are declared below, next to the keyboard shortcuts they mirror.
    [[nodiscard]] bool can_cut_text() const override;
    [[nodiscard]] bool can_copy_text() const override;
    [[nodiscard]] bool can_paste_text() const override;
    bool cut_text() override;
    bool copy_text() override;
    bool paste_text() override;
    void set_clipboard_text(const std::string& text) override;

    void show_overlay(std::string component_id, const Props& props, float x,
                      float y) override {
        if (m_overlay.visible && m_overlay.component == component_id &&
            m_overlay.props == props && m_overlay.x == x && m_overlay.y == y) {
            return;
        }
        m_overlay.visible = true;
        m_overlay.component = std::move(component_id);
        m_overlay.props = props;
        m_overlay.x = x;
        m_overlay.y = y;
        m_dirty = true;
    }

    void hide_overlay() override {
        if (!m_overlay.visible) return;
        m_overlay.visible = false;
        m_overlay.component.clear();
        m_overlay.props = Props{};
        m_dirty = true;
    }
};

AppState* state_of(GLFWwindow* window) {
    return static_cast<AppState*>(glfwGetWindowUserPointer(window));
}

std::string edit_key(const Frame& frame, NodeId id) {
    const Node& node = frame.node(id);
    if (!node.key.empty()) return node.key;
    return "#" + std::to_string(id);
}

std::string resize_key(const Frame& frame, NodeId id) {
    const Node& node = frame.node(id);
    if (!node.resize_key.empty()) return node.resize_key;
    return "#resize" + std::to_string(id);
}

// Move one UTF-8 codepoint backwards/forwards without splitting a sequence.
uint32_t previous_byte(const std::string& text, uint32_t at) {
    if (at == 0) return 0;
    uint32_t i = at - 1;
    while (i > 0 && (uint8_t(text[i]) & 0xC0) == 0x80) --i;
    return i;
}

uint32_t next_byte(const std::string& text, uint32_t at) {
    if (at >= text.size()) return uint32_t(text.size());
    uint32_t i = at + 1;
    while (i < text.size() && (uint8_t(text[i]) & 0xC0) == 0x80) ++i;
    return i;
}

void append_utf8(std::string& out, uint32_t codepoint) {
    if (codepoint <= 0x7F) {
        out.push_back(char(codepoint));
    } else if (codepoint <= 0x7FF) {
        out.push_back(char(0xC0 | (codepoint >> 6)));
        out.push_back(char(0x80 | (codepoint & 0x3F)));
    } else if (codepoint <= 0xFFFF) {
        out.push_back(char(0xE0 | (codepoint >> 12)));
        out.push_back(char(0x80 | ((codepoint >> 6) & 0x3F)));
        out.push_back(char(0x80 | (codepoint & 0x3F)));
    } else if (codepoint <= 0x10FFFF) {
        out.push_back(char(0xF0 | (codepoint >> 18)));
        out.push_back(char(0x80 | ((codepoint >> 12) & 0x3F)));
        out.push_back(char(0x80 | ((codepoint >> 6) & 0x3F)));
        out.push_back(char(0x80 | (codepoint & 0x3F)));
    }
}

uint32_t caret_from_point(const Frame& frame, NodeId id, float x, float y) {
    const Node& node = frame.node(id);
    const float inner_w =
        std::max(0.0f, node.rect.w - node.style.padding.left - node.style.padding.right -
                           node.style.border_width * 2.0f);
    txt::TextProps props =
        txt::props_from_style(node.style, node.resolved_font_size, node.text);
    props.runs = node.runs;
    const float base_x = node.rect.x + node.style.padding.left +
                         node.style.border_width + node.style.text_offset_x;
    const float base_y = node.rect.y + node.style.padding.top +
                         node.style.border_width + node.style.text_offset_y;
    return txt::caret_at(node.font, props, node.text, inner_w, x - base_x, y - base_y);
}

bool shortcut_allowed(const Frame& frame, NodeId id, Shortcut shortcut) {
    if (!shortcuts::enabled(shortcut)) return false;
    if (id == kInvalidNode || id >= frame.node_count()) return false;
    return (frame.node(id).disabled_shortcuts & shortcut_mask(shortcut)) == 0;
}

NodeId focused_node(const AppState& state) {
    if (state.m_focused_edit.empty()) return kInvalidNode;
    for (NodeId i = 0; i < state.frame.node_count(); ++i) {
        const Node& node = state.frame.node(i);
        if (node.editable && node.focused &&
            edit_key(state.frame, i) == state.m_focused_edit) {
            return i;
        }
    }
    return kInvalidNode;
}

bool has_selection(const Frame& frame, NodeId id) {
    const TextSelection& selection = frame.selection();
    if (!selection.active || selection.empty()) return false;
    const NodeId first = std::min(selection.anchor_node, selection.focus_node);
    const NodeId last = std::max(selection.anchor_node, selection.focus_node);
    return id >= first && id <= last;
}

void clear_selection(Frame& frame) {
    TextSelection& selection = frame.selection();
    selection.active = false;
    selection.anchor_node = kInvalidNode;
    selection.focus_node = kInvalidNode;
    selection.anchor = 0;
    selection.focus = 0;
}

// ── IME integration helpers (defined after notify_text_change) ──────────────
void ime_sync_focus(AppState& state);
void ime_update_context(AppState& state);
void ime_sync_edit_preedit(AppState& state, NodeId node_id, const std::string& key);
void ime_set_edit_preedit(AppState& state, const ime::ImePreedit& preedit);
void ime_clear_edit_preedit(AppState& state);
void ime_commit_edit(AppState& state, std::string_view text);
bool ime_delete_edit(AppState& state, int offset_chars, int n_chars);
NodeId ime_surface_node(AppState& state, std::string_view key);

// Drops an active edit/selection and asks for a rebuild when anything changed:
// the focused node's caret/border live in the frame built while it was focused,
// so a repaint alone leaves the old input looking selected until the next
// unrelated rebuild.
bool blur_editing(AppState& state) {
    const bool changed = !state.m_focused_edit.empty() ||
                         state.m_focused_node != kInvalidNode ||
                         state.frame.selection().active ||
                         state.frame.selection().anchor_node != kInvalidNode ||
                         state.frame.selection().focus_node != kInvalidNode;
    if (!state.m_focused_edit.empty()) {
        auto it = state.m_edits.find(state.m_focused_edit);
        if (it != state.m_edits.end()) {
            ime::ime_editable_clear_preedit(it->second);
            it->second.anchor = it->second.caret;
        }
        state.m_focused_edit.clear();
        state.m_focused_node = kInvalidNode;
        clear_selection(state.frame);
        ime_sync_focus(state);
        state.m_ime_context_dirty = true;
        state.m_dirty = true;
        return true;
    }
    clear_selection(state.frame);
    state.m_focused_edit.clear();
    state.m_focused_node = kInvalidNode;
    if (changed) state.m_dirty = true;
    return changed;
}

void select_all(AppState& state, NodeId node_id, const AppState::EditState& edit) {
    TextSelection& selection = state.frame.selection();
    selection.anchor_node = node_id;
    selection.focus_node = node_id;
    selection.anchor = 0;
    selection.focus = uint32_t(edit.text.size());
    selection.active = selection.anchor != selection.focus;
    state.m_dirty = true;
}

void erase_selection(AppState& state, NodeId node_id, AppState::EditState& edit) {
    TextSelection& selection = state.frame.selection();
    if (!has_selection(state.frame, node_id) || !selection.single_node()) return;
    const uint32_t start = std::min(selection.start(), uint32_t(edit.text.size()));
    const uint32_t end = std::min(selection.end(), uint32_t(edit.text.size()));
    if (start >= end) return;
    edit.text.erase(start, end - start);
    edit.caret = start;
    selection.anchor = start;
    selection.focus = start;
    selection.active = false;
}

std::string selected_text(const AppState& state, NodeId node_id) {
    const TextSelection& selection = state.frame.selection();
    if (!has_selection(state.frame, node_id) || !selection.single_node()) return {};
    const auto it = state.m_edits.find(state.m_focused_edit);
    if (it == state.m_edits.end()) return {};
    const std::string& text = it->second.text;
    const uint32_t start = std::min(selection.start(), uint32_t(text.size()));
    const uint32_t end = std::min(selection.end(), uint32_t(text.size()));
    return start < end ? text.substr(start, end - start) : std::string{};
}

std::string visual_text(const Node& node) {
    if (node.runs.empty()) return node.text;
    std::string out;
    for (const TextRun& run : node.runs) out += run.text;
    return out;
}

std::string clipboard_text(std::string text, bool multiline) {
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        if (c == '\r') continue;
        if (!multiline && (c == '\n' || c == '\t')) {
            out.push_back(' ');
        } else {
            out.push_back(c);
        }
    }
    return out;
}

uint32_t line_start_byte(const std::string& text, uint32_t at) {
    at = std::min(at, uint32_t(text.size()));
    if (at == 0) return 0;
    const size_t newline = text.rfind('\n', at - 1);
    return newline == std::string::npos ? 0 : uint32_t(newline + 1);
}

uint32_t line_end_byte(const std::string& text, uint32_t at) {
    at = std::min(at, uint32_t(text.size()));
    const size_t newline = text.find('\n', at);
    return newline == std::string::npos ? uint32_t(text.size()) : uint32_t(newline);
}

uint32_t vertical_caret(const Node& node, uint32_t caret, int direction) {
    if (node.text.empty()) return caret;
    const float inner_w =
        std::max(0.0f, node.rect.w - node.style.padding.left - node.style.padding.right -
                           node.style.border_width * 2.0f);
    txt::TextProps props =
        txt::props_from_style(node.style, node.resolved_font_size, node.text);
    props.runs = node.runs;
    const txt::Layout layout = txt::layout(node.font, props, node.text, inner_w);
    if (layout.lines.size() < 2 || layout.line_height <= 0.0f) return caret;

    const txt::CaretPosition current = txt::caret_position(layout, caret);
    const long target = long(current.line) + direction;
    if (target < 0 || target >= long(layout.lines.size())) return caret;
    const float y = (float(target) + 0.5f) * layout.line_height;
    return txt::caret_at(node.font, props, node.text, inner_w, current.x, y);
}

// A user-resized box may not grow past an axis where its parent has a definite
// size. Axes the parent sizes from its content stay free, so a field inside an
// auto-height card still grows and pushes the card instead of being capped.
void clamp_resize_to_parent(const Frame& frame, NodeId target, float& width,
                            float& height) {
    const Node& node = frame.node(target);
    if (node.parent == kInvalidNode || node.parent >= frame.node_count()) return;
    const Node& parent = frame.node(node.parent);
    const Style& ps = parent.style;
    const bool root_parent = parent.parent == kInvalidNode;
    const float inner_w = parent.rect.w - ps.padding.left - ps.padding.right -
                          ps.border_width * 2.0f - node.style.margin.left -
                          node.style.margin.right;
    const float inner_h = parent.rect.h - ps.padding.top - ps.padding.bottom -
                          ps.border_width * 2.0f - node.style.margin.top -
                          node.style.margin.bottom;
    if (ps.width.is_definite() || root_parent) {
        width = std::min(width, std::max(0.0f, inner_w));
    }
    if (ps.height.is_definite() || root_parent) {
        height = std::min(height, std::max(0.0f, inner_h));
    }
}

void apply_resize_sizes(AppState& state, NodeId id) {
    Node& node = state.frame.node(id);
    if (node.resizable && !node.resize_key.empty()) {
        const auto it = state.m_resizes.find(node.resize_key);
        if (it != state.m_resizes.end()) {
            node.style.width = px(it->second.width);
            node.style.height = px(it->second.height);
        }
    }
    for (const NodeId child : node.children) apply_resize_sizes(state, child);
}

std::string split_key(const Frame& frame, NodeId id) {
    const Node& node = frame.node(id);
    if (!node.split_key.empty()) return node.split_key;
    return "#split" + std::to_string(id);
}

bool splitter_neighbors(const Frame& frame, NodeId id, NodeId& before, NodeId& after) {
    before = kInvalidNode;
    after = kInvalidNode;
    if (id == kInvalidNode || id >= frame.node_count()) return false;

    const Node& node = frame.node(id);
    if (node.parent == kInvalidNode || node.parent >= frame.node_count()) return false;
    const Node& parent = frame.node(node.parent);

    int index = -1;
    for (size_t i = 0; i < parent.children.size(); ++i) {
        if (parent.children[i] == id) {
            index = int(i);
            break;
        }
    }
    if (index < 0) return false;

    for (int i = index - 1; i >= 0; --i) {
        const Node& sibling = frame.node(parent.children[size_t(i)]);
        if (sibling.style.position != PositionMode::Absolute) {
            before = parent.children[size_t(i)];
            break;
        }
    }
    for (size_t i = size_t(index) + 1; i < parent.children.size(); ++i) {
        const Node& sibling = frame.node(parent.children[i]);
        if (sibling.style.position != PositionMode::Absolute) {
            after = parent.children[i];
            break;
        }
    }
    return before != kInvalidNode && after != kInvalidNode;
}

// The bar owns no panels: it only tells its two adjacent flow siblings how to
// share the parent's main axis. Both are normalized to borderless rounded
// boxes because that is the split layout this component represents.
void apply_splitter_sizes(AppState& state, NodeId id) {
    Node& node = state.frame.node(id);
    if (node.splitter && node.parent != kInvalidNode) {
        const Node& parent = state.frame.node(node.parent);
        const bool row = node.split_axis == FlexDirection::Row;
        const bool axis_matches = row ? parent.style.direction == FlexDirection::Row
                                      : parent.style.direction == FlexDirection::Column;
        NodeId before = kInvalidNode;
        NodeId after = kInvalidNode;
        if (axis_matches && splitter_neighbors(state.frame, id, before, after)) {
            const std::string key = split_key(state.frame, id);
            const auto it = state.m_splits.find(key);
            const float ratio = std::clamp(
                it == state.m_splits.end() ? node.split_ratio : it->second, 0.0f, 1.0f);
            const auto style_pane = [&](NodeId pane_id, float grow) {
                Node& pane = state.frame.node(pane_id);
                pane.style.flex_basis = px(0.0f);
                pane.style.grow = grow;
                pane.style.shrink = 1.0f;
                if (node.split_style_panels &&
                    (pane.style.bg.visible() || pane.style.border_width > 0.0f)) {
                    // Keep the panel's own border/radius (if any) — only clip
                    // for the split look, do not wipe borders or override radius.
                    pane.style.clip = true;
                }
            };
            style_pane(before, ratio);
            style_pane(after, 1.0f - ratio);
        }
    }
    for (const NodeId child : node.children) apply_splitter_sizes(state, child);
}

bool begin_splitter_drag(AppState& state, NodeId id) {
    state.m_splitter_drag = {};
    if (id == kInvalidNode || id >= state.frame.node_count()) return false;

    const Node& node = state.frame.node(id);
    if (!node.splitter || node.parent == kInvalidNode) return false;
    const Node& parent = state.frame.node(node.parent);
    const bool row = node.split_axis == FlexDirection::Row;
    if (row != (parent.style.direction == FlexDirection::Row)) return false;

    NodeId before = kInvalidNode;
    NodeId after = kInvalidNode;
    if (!splitter_neighbors(state.frame, id, before, after)) return false;

    const Node& a = state.frame.node(before);
    const Node& b = state.frame.node(after);
    const float total = row ? a.rect.w + b.rect.w : a.rect.h + b.rect.h;
    if (total <= 0.0f) return false;

    state.m_splitter_drag.valid = true;
    state.m_splitter_drag.before = before;
    state.m_splitter_drag.after = after;
    state.m_splitter_drag.total = total;
    state.m_splitter_drag.gap = parent.style.gap;
    state.m_splitter_drag.origin = row ? a.rect.x : a.rect.y;
    state.m_splitter_drag.bar = row ? node.rect.w : node.rect.h;
    state.m_splitter_drag.min_a = node.split_min_a;
    state.m_splitter_drag.min_b = node.split_min_b;
    state.m_splitter_drag.row = row;
    return true;
}

bool update_splitter_drag(AppState& state) {
    const AppState::SplitterDrag& drag = state.m_splitter_drag;
    if (!drag.valid || state.m_splitter_node == kInvalidNode ||
        state.m_splitter_node >= state.frame.node_count()) {
        return false;
    }
    if (drag.before >= state.frame.node_count() || drag.after >= state.frame.node_count()) {
        return false;
    }

    const float pointer = drag.row ? state.m_mouse_x : state.m_mouse_y;
    const float wanted = pointer - drag.origin - drag.gap - drag.bar * 0.5f;

    float min_a = std::min(drag.min_a, drag.total);
    float min_b = std::min(drag.min_b, drag.total);
    if (min_a + min_b > drag.total) {
        const float scale = drag.total / (min_a + min_b);
        min_a *= scale;
        min_b *= scale;
    }
    const float next =
        std::clamp(wanted, min_a, std::max(min_a, drag.total - min_b)) / drag.total;

    const std::string key = split_key(state.frame, state.m_splitter_node);
    const auto [it, inserted] = state.m_splits.try_emplace(key, next);
    if (!inserted) {
        if (std::fabs(it->second - next) < 0.0001f) return false;
        it->second = next;
    }

    const auto apply_pane = [&](NodeId pane_id, float grow) {
        Node& pane = state.frame.node(pane_id);
        pane.style.flex_basis = px(0.0f);
        pane.style.grow = grow;
        pane.style.shrink = 1.0f;
    };
    apply_pane(drag.before, next);
    apply_pane(drag.after, 1.0f - next);

    // No frame rebuild: layout and draw the edited tree in place.
    state.m_reflow = true;
    return true;
}

void reset_caret_blink(AppState& state) {
    state.m_caret_blink_start = glfwGetTime();
    state.frame.set_caret_visible(true);
    state.m_needs_render = true;
    state.m_ime_context_dirty = true;
}

void update_caret_blink(AppState& state) {
    const bool owner = !state.m_focused_edit.empty() ||
                       state.m_focused_surface != kInvalidNode;
    if (!owner) {
        if (!state.frame.caret_visible()) {
            state.frame.set_caret_visible(true);
            state.m_needs_render = true;
        }
        return;
    }
    const double phase =
        std::fmod(glfwGetTime() - state.m_caret_blink_start, 1.0);
    const bool visible = phase < 0.5;
    if (visible == state.frame.caret_visible()) return;
    state.frame.set_caret_visible(visible);
    // Edit fields paint their caret dynamically in the renderer. Focusable
    // surfaces (code editor, terminal) embed the caret in the built tree, so
    // they need a rebuild to cross the blink boundary.
    if (state.m_focused_surface != kInvalidNode) state.m_dirty = true;
    else state.m_needs_render = true;
}

// Walks the tree once, reusing one path buffer: building "a/b/c" with string
// concatenation allocated per node per rebuild, which is most of what a deep
// tree paid on every scroll.
void apply_scroll_offsets(AppState& state, NodeId id, std::string& path) {
    Node& node = state.frame.node(id);
    if (node.scroll_key.empty()) node.scroll_key = path;
    if (node.style.scroll.enabled) {
        const auto it = state.m_scroll_offsets.find(node.scroll_key);
        node.scroll_offset = it == state.m_scroll_offsets.end() ? 0.0f : it->second;
        const auto it_x = state.m_scroll_offsets_x.find(node.scroll_key);
        node.scroll_offset_x = it_x == state.m_scroll_offsets_x.end() ? 0.0f : it_x->second;
        const auto it_t = state.m_scroll_targets.find(node.scroll_key);
        node.scroll_target = it_t == state.m_scroll_targets.end() ? node.scroll_offset
                                                                  : it_t->second;
        const auto it_tx = state.m_scroll_targets_x.find(node.scroll_key);
        node.scroll_target_x =
            it_tx == state.m_scroll_targets_x.end() ? node.scroll_offset_x : it_tx->second;
        node.scroll_animating = node.scroll_target != node.scroll_offset;
        node.scroll_animating_x = node.scroll_target_x != node.scroll_offset_x;
        if (node.virtualized && !node.scroll_key.empty()) {
            state.m_virtual_built[node.scroll_key] = node.scroll_offset;
        }
    }
    const size_t base = path.size();
    for (size_t i = 0; i < node.children.size(); ++i) {
        path.push_back('/');
        path += std::to_string(i);
        apply_scroll_offsets(state, node.children[i], path);
        path.resize(base);
    }
}

void store_scroll_offsets(AppState& state, NodeId id) {
    const Node& node = state.frame.node(id);
    if (node.style.scroll.enabled && !node.scroll_key.empty()) {
        state.m_scroll_offsets[node.scroll_key] = node.scroll_offset;
        state.m_scroll_offsets_x[node.scroll_key] = node.scroll_offset_x;
        state.m_scroll_targets[node.scroll_key] = node.scroll_target;
        state.m_scroll_targets_x[node.scroll_key] = node.scroll_target_x;
    }
    for (const NodeId child : node.children) store_scroll_offsets(state, child);
}

void clear_surface_focus(AppState& state) {
    if (state.m_focused_surface != kInvalidNode ||
        !state.m_focused_surface_key.empty()) {
        state.m_dirty = true;
    }
    state.m_focused_surface = kInvalidNode;
    state.m_focused_surface_key.clear();
    if (state.m_focused_edit.empty()) {
        ime_sync_focus(state);
        state.m_ime_context_dirty = true;
    }
}

void focus_surface_node(AppState& state, NodeId id) {
    const std::string next_key = state.frame.node(id).key;
    const bool had_edit = !state.m_focused_edit.empty() ||
                          state.m_focused_node != kInvalidNode ||
                          state.frame.selection().active ||
                          state.frame.selection().anchor_node != kInvalidNode;
    const bool changed = had_edit || state.m_focused_surface_key != next_key;
    state.m_focused_surface = id;
    state.m_focused_surface_key = next_key;
    // Surface focus replaces edit focus and its selection.
    state.m_focused_edit.clear();
    state.m_focused_node = kInvalidNode;
    clear_selection(state.frame);
    if (changed) state.m_dirty = true;
    ime_sync_focus(state);
    state.m_ime_context_dirty = true;
    // The surface draws its own caret; start it visible and restart the phase.
    reset_caret_blink(state);
}

NodeId surface_ancestor(const AppState& state, NodeId id) {
    for (NodeId cur = id; cur != kInvalidNode; cur = state.frame.node(cur).parent) {
        if (state.frame.node(cur).focusable) return cur;
    }
    return kInvalidNode;
}

bool offer_key_to_surface(AppState& state, int key, int action, int mods) {
    if (state.m_focused_surface == kInvalidNode ||
        state.m_focused_surface >= state.frame.node_count()) {
        return false;
    }
    for (NodeId cur = state.m_focused_surface; cur != kInvalidNode;
         cur = state.frame.node(cur).parent) {
        const auto& handler = state.frame.node(cur).on_key;
        if (handler && handler(key, action, mods)) return true;
    }
    return false;
}

bool offer_char_to_surface(AppState& state, unsigned int codepoint) {
    if (state.m_focused_surface == kInvalidNode ||
        state.m_focused_surface >= state.frame.node_count()) {
        return false;
    }
    for (NodeId cur = state.m_focused_surface; cur != kInvalidNode;
         cur = state.frame.node(cur).parent) {
        const auto& handler = state.frame.node(cur).on_char;
        if (handler && handler(codepoint)) return true;
    }
    return false;
}

void apply_surface_focus_request(AppState& state) {
    if (state.m_surface_focus_request.empty()) return;
    const std::string key = std::move(state.m_surface_focus_request);
    state.m_surface_focus_request.clear();
    for (NodeId id = 0; id < state.frame.node_count(); ++id) {
        const Node& node = state.frame.node(id);
        if (node.focusable && node.key == key) {
            focus_surface_node(state, id);
            return;
        }
    }
}

// Re-resolve the focused surface by key in the fresh tree (ids change on
// rebuild), mirroring how edit focus survives via sync_editable.
void sync_surface_focus(AppState& state) {
    state.m_focused_surface = kInvalidNode;
    if (state.m_focused_surface_key.empty()) return;
    for (NodeId id = 0; id < state.frame.node_count(); ++id) {
        Node& node = state.frame.node(id);
        if (node.focusable && node.key == state.m_focused_surface_key) {
            state.m_focused_surface = id;
            node.focused = true;
            return;
        }
    }
    state.m_focused_surface_key.clear();
}

// A pointer handler captured on press must survive rebuilds that shift node
// ids (dragging a resize handle changes layout while the gesture is live).
// Re-resolve it independently from keyboard/surface focus via its stable key.
void sync_pointer_surface(AppState& state) {
    if (state.m_pointer_surface_key.empty()) return;
    if (state.m_pointer_surface < state.frame.node_count() &&
        state.frame.node(state.m_pointer_surface).key ==
            state.m_pointer_surface_key) {
        return;
    }
    state.m_pointer_surface = kInvalidNode;
    for (NodeId id = 0; id < state.frame.node_count(); ++id) {
        if (state.frame.node(id).key == state.m_pointer_surface_key) {
            state.m_pointer_surface = id;
            return;
        }
    }
    state.m_pointer_surface_key.clear();
}

// Drag surfaces write state while the pointer is held, which schedules a
// rebuild. Re-resolve the active drag node by its stable Element::key after
// every build so the gesture keeps targeting the same control even when node
// ids shift or optional siblings appear/disappear.
void sync_drag_node(AppState& state) {
    if (state.m_drag_node_key.empty()) return;
    if (state.m_drag_node < state.frame.node_count() &&
        state.frame.node(state.m_drag_node).key == state.m_drag_node_key) {
        return;
    }
    state.m_drag_node = kInvalidNode;
    for (NodeId id = 0; id < state.frame.node_count(); ++id) {
        const Node& node = state.frame.node(id);
        if (node.key == state.m_drag_node_key && (node.on_drag || node.on_drag_xy)) {
            state.m_drag_node = id;
            return;
        }
    }
    state.m_drag_node_key.clear();
}

// A focus asked for by the app (Ui::focus_edit), applied after the rebuild so
// the node it names exists: caret at the end of the buffer, no pointer needed.
void apply_focus_request(AppState& state) {
    if (state.m_focus_request.empty()) return;
    const std::string key = std::move(state.m_focus_request);
    state.m_focus_request.clear();
    for (NodeId id = 0; id < state.frame.node_count(); ++id) {
        if (edit_key(state.frame, id) != key) continue;
        Node& node = state.frame.node(id);
        auto [it, inserted] = state.m_edits.try_emplace(key);
        if (inserted) it->second.text = node.text_placeholder ? "" : node.text;
        it->second.caret = uint32_t(it->second.text.size());
        state.m_focused_edit = key;
        state.m_focused_node = id;
        node.focused = true;
        node.caret = it->second.caret;
        it->second.multiline = node.multiline;
        it->second.anchor = it->second.caret;
        it->second.history.seal();
        state.m_caret_blink_start = glfwGetTime();
        ime_sync_focus(state);
        state.m_ime_context_dirty = true;
        return;
    }
}

void focus_editable(AppState& state, NodeId id, float x, float y) {
    clear_surface_focus(state);
    Node& node = state.frame.node(id);
    const std::string key = edit_key(state.frame, id);
    auto [it, inserted] = state.m_edits.try_emplace(key);
    if (inserted) it->second.text = node.text_placeholder ? "" : node.text;
    state.m_focused_edit = key;
    state.m_focused_node = id;

    AppState::EditState& edit = it->second;
    // text_placeholder describes the *initial* empty value, not the current
    // buffer: once the user has typed, a click must place the caret where it
    // landed instead of resetting it to 0.
    if (edit.text.empty()) {
        edit.caret = 0;
    } else {
        edit.caret = caret_from_point(state.frame, id, x, y);
    }
    if (edit.caret > edit.text.size()) edit.caret = uint32_t(edit.text.size());
    edit.multiline = node.multiline;
    edit.anchor = edit.caret;
    edit.history.seal();
    node.focused = true;
    node.caret = edit.caret;
    reset_caret_blink(state);
    ime_sync_focus(state);
    state.m_ime_context_dirty = true;
    state.m_dirty = true; // focus changes the rendered text/placeholder
}

void notify_text_change(AppState& state, NodeId id, const std::string& text) {
    state.m_ime_context_dirty = true;
    if (id == kInvalidNode || id >= state.frame.node_count()) return;
    // Callbacks attached to the editable node AND to any wrapper around it
    // (composite inputs such as field::build or multilineinput) run here:
    // the event bubbles like on_enter/on_escape do for keyboard handlers.
    std::vector<std::function<void(const std::string&)>> handlers;
    for (NodeId cur = id; cur != kInvalidNode && cur < state.frame.node_count();
         cur = state.frame.node(cur).parent) {
        if (state.frame.node(cur).on_text_change) {
            handlers.push_back(state.frame.node(cur).on_text_change);
        }
    }
    for (auto& handler : handlers) handler(text);
}

NodeId ime_surface_node(AppState& state, std::string_view key) {
    if (key.empty() || state.frame.root() == kInvalidNode) return kInvalidNode;
    NodeId fallback = kInvalidNode;
    for (NodeId id = 0; id < state.frame.node_count(); ++id) {
        const Node& node = state.frame.node(id);
        if (node.key != key) continue;
        if (node.focusable) return id;
        if (fallback == kInvalidNode) fallback = id;
    }
    return fallback;
}

void ime_set_edit_preedit(AppState& state, const ime::ImePreedit& preedit) {
    if (state.m_focused_edit.empty()) return;
    auto it = state.m_edits.find(state.m_focused_edit);
    if (it == state.m_edits.end()) return;
    AppState::EditState& edit = it->second;
    ime::ime_editable_apply_preedit(edit, preedit);
    const NodeId id = focused_node(state);
    if (id != kInvalidNode) {
        Node& node = state.frame.node(id);
        const ime::ImeConfig& cfg = state.m_ime.config();
        if (cfg.preedit.visible) {
            ime::ime_editable_apply_node(edit, node, true, cfg.preedit.underline);
        } else {
            ime::ime_clear_node_preedit(node);
        }
    }
    state.m_dirty = true;
    state.m_needs_render = true;
    state.m_ime_context_dirty = true;
}

void ime_clear_edit_preedit(AppState& state) {
    if (state.m_focused_edit.empty()) return;
    auto it = state.m_edits.find(state.m_focused_edit);
    if (it == state.m_edits.end()) return;
    ime::ime_editable_clear_preedit(it->second);
    const NodeId id = focused_node(state);
    if (id != kInvalidNode) ime::ime_clear_node_preedit(state.frame.node(id));
    state.m_dirty = true;
    state.m_needs_render = true;
    state.m_ime_context_dirty = true;
}

void ime_sync_edit_preedit(AppState& state, NodeId node_id, const std::string& key) {
    if (node_id == kInvalidNode || node_id >= state.frame.node_count()) return;
    Node& node = state.frame.node(node_id);
    auto it = state.m_edits.find(key);
    if (it == state.m_edits.end()) {
        ime::ime_clear_node_preedit(node);
        return;
    }
    AppState::EditState& edit = it->second;
    const bool focused = key == state.m_focused_edit;
    if (focused && state.m_ime.enabled() && state.m_ime.active_client() == key) {
        const ime::ImeConfig& cfg = state.m_ime.config();
        if (edit.has_preedit && cfg.preedit.visible) {
            ime::ime_editable_apply_node(edit, node, true, cfg.preedit.underline);
        } else {
            ime::ime_clear_node_preedit(node);
        }
    } else {
        if (edit.has_preedit) ime::ime_editable_clear_preedit(edit);
        ime::ime_clear_node_preedit(node);
    }
}

void ime_commit_edit(AppState& state, std::string_view text) {
    if (state.m_focused_edit.empty()) return;
    const NodeId id = focused_node(state);
    if (id == kInvalidNode) return;
    auto it = state.m_edits.find(state.m_focused_edit);
    if (it == state.m_edits.end()) return;
    AppState::EditState& edit = it->second;
    Node& node = state.frame.node(id);
    edit.multiline = node.multiline;
    if (has_selection(state.frame, id)) {
        const TextSelection& selection = state.frame.selection();
        const uint32_t start =
            std::min(selection.start(), uint32_t(edit.text.size()));
        const uint32_t end = std::min(selection.end(), uint32_t(edit.text.size()));
        edit.anchor = start;
        edit.caret = end;
    } else {
        edit.anchor = edit.caret;
    }
    if (!ime::ime_editable_commit(edit, text, true, "ime")) return;
    clear_selection(state.frame);
    ime::ime_editable_clear_preedit(edit);
    edit.anchor = edit.caret;
    node.caret = edit.caret;
    notify_text_change(state, id, edit.text);
    state.m_dirty = true;
    state.m_needs_render = true;
    state.m_ime_context_dirty = true;
    reset_caret_blink(state);
}

bool ime_delete_edit(AppState& state, int offset_chars, int n_chars) {
    if (state.m_focused_edit.empty()) return false;
    const NodeId id = focused_node(state);
    if (id == kInvalidNode) return false;
    auto it = state.m_edits.find(state.m_focused_edit);
    if (it == state.m_edits.end()) return false;
    AppState::EditState& edit = it->second;
    if (!ime::ime_editable_delete_surrounding(edit, offset_chars, n_chars)) return false;
    clear_selection(state.frame);
    edit.anchor = edit.caret;
    state.frame.node(id).caret = edit.caret;
    notify_text_change(state, id, edit.text);
    state.m_dirty = true;
    state.m_needs_render = true;
    state.m_ime_context_dirty = true;
    reset_caret_blink(state);
    return true;
}

void ime_sync_focus(AppState& state) {
    std::string desired;
    bool edit_client = false;
    if (state.m_window_focused && state.m_ime.enabled()) {
        if (!state.m_focused_edit.empty()) {
            const NodeId id = focused_node(state);
            if (id != kInvalidNode && state.frame.node(id).ime_enabled) {
                desired = state.m_focused_edit;
                edit_client = true;
            }
        } else if (state.m_focused_surface != kInvalidNode &&
                   state.m_focused_surface < state.frame.node_count()) {
            const Node& node = state.frame.node(state.m_focused_surface);
            if (node.ime_enabled && node.focusable && !node.key.empty()) {
                desired = node.key;
            }
        }
    }
    if (desired == state.m_ime.active_client()) {
        if (desired.empty() && state.m_ime.has_client()) state.m_ime.blur_client();
        return;
    }
    if (desired.empty()) {
        if (state.m_ime.has_client()) state.m_ime.blur_client();
        return;
    }
    if (edit_client) {
        ime::ImeClientCallbacks callbacks;
        callbacks.on_preedit = [&state](const ime::ImePreedit& preedit) {
            ime_set_edit_preedit(state, preedit);
        };
        callbacks.on_preedit_clear = [&state] { ime_clear_edit_preedit(state); };
        callbacks.on_commit = [&state](std::string_view text) {
            ime_commit_edit(state, text);
        };
        callbacks.on_delete_surrounding = [&state](int offset_chars, int n_chars) {
            return ime_delete_edit(state, offset_chars, n_chars);
        };
        callbacks.on_reset = [&state] { ime_clear_edit_preedit(state); };
        state.m_ime.focus_client(desired, std::move(callbacks));
    } else {
        const std::string client = desired;
        ime::ImeClientCallbacks callbacks;
        callbacks.on_preedit = [&state](const ime::ImePreedit&) {
            state.m_dirty = true;
            state.m_needs_render = true;
        };
        callbacks.on_preedit_clear = [&state] {
            state.m_dirty = true;
            state.m_needs_render = true;
        };
        callbacks.on_commit = [&state, client](std::string_view text) {
            const NodeId id = ime_surface_node(state, client);
            if (id != kInvalidNode) {
                const NodeImeState* ims = node_ime(state.frame.node(id));
                if (ims && ims->on_commit) ims->on_commit(text);
            }
            state.m_dirty = true;
            state.m_ime_context_dirty = true;
        };
        callbacks.on_delete_surrounding = [&state, client](int offset_chars,
                                                          int n_chars) -> bool {
            const NodeId id = ime_surface_node(state, client);
            if (id == kInvalidNode) return false;
            const NodeImeState* ims = node_ime(state.frame.node(id));
            const bool handled =
                ims && ims->on_delete_surrounding
                    ? ims->on_delete_surrounding(offset_chars, n_chars)
                    : false;
            if (handled) {
                state.m_dirty = true;
                state.m_ime_context_dirty = true;
            }
            return handled;
        };
        callbacks.on_reset = [&state, client] {
            const NodeId id = ime_surface_node(state, client);
            if (id != kInvalidNode) {
                const NodeImeState* ims = node_ime(state.frame.node(id));
                if (ims && ims->on_reset) ims->on_reset();
            }
            state.m_dirty = true;
            state.m_needs_render = true;
        };
        state.m_ime.focus_client(desired, std::move(callbacks));
    }
    state.m_ime_context_dirty = true;
}

void ime_update_context(AppState& state) {
    if (!state.m_ime_context_dirty) return;
    state.m_ime_context_dirty = false;
    if (!state.m_ime.has_client() || !state.m_window_focused) return;
    const std::string client(state.m_ime.active_client());

    // Wayland has no global coordinates: the rect stays relative to the window.
    // IBus clients send it times the integer scale (GTK's scale factor) and the
    // shell divides by the same number, also when the real scale is fractional.
    int window_x = 0, window_y = 0;
    if (state.m_window && !state.m_wayland)
        glfwGetWindowPos(state.m_window, &window_x, &window_y);
    float scale = state.m_scale > 0.0f ? state.m_scale : 1.0f;
    if (state.m_wayland) scale = std::ceil(scale);

    if (!state.m_focused_edit.empty() && client == state.m_focused_edit) {
        const NodeId id = focused_node(state);
        auto it = state.m_edits.find(state.m_focused_edit);
        if (id == kInvalidNode || it == state.m_edits.end()) return;
        AppState::EditState& edit = it->second;
        const Node& node = state.frame.node(id);
        uint32_t anchor = edit.caret;
        const TextSelection& selection = state.frame.selection();
        if (selection.active && selection.single_node() && selection.anchor_node == id) {
            anchor = std::min(selection.anchor, uint32_t(edit.text.size()));
        }
        ime::ImeEditableState snapshot;
        snapshot.text = edit.text;
        snapshot.caret = std::min(edit.caret, uint32_t(edit.text.size()));
        snapshot.anchor = std::min(anchor, uint32_t(edit.text.size()));
        state.m_ime.set_surrounding_text(ime::ime_editable_surrounding(
            snapshot, state.m_ime.config().max_surrounding_chars));

        const float inner_w =
            std::max(0.0f, node.rect.w - node.style.padding.left -
                               node.style.padding.right - node.style.border_width * 2.0f);
        txt::TextProps props =
            txt::props_from_style(node.style, node.resolved_font_size, node.text);
        props.runs = node.runs;
        const txt::Layout& layout = txt::layout(node.font, props, node.text, inner_w);
        const txt::CaretPosition caret_pos =
            txt::caret_position(layout, snapshot.caret);
        float local_x = node.rect.x + node.style.padding.left +
                        node.style.border_width + node.style.text_offset_x + caret_pos.x;
        const float local_y = node.rect.y + node.style.padding.top +
                              node.style.border_width + node.style.text_offset_y +
                              float(caret_pos.line) * layout.line_height;
        if (edit.has_preedit && !edit.preedit.text.empty()) {
            const uint32_t cursor = std::min(edit.preedit.cursor,
                                             uint32_t(edit.preedit.text.size()));
            if (cursor > 0) {
                local_x += txt::measure(node.font, props,
                                        edit.preedit.text.substr(0, cursor), inner_w)
                               .width;
            }
        }
        ime::ImeRect rect;
        rect.x = (float(window_x) + local_x) * scale;
        rect.y = (float(window_y) + local_y) * scale;
        rect.w = scale;
        rect.h = std::max(1.0f, layout.line_height) * scale;
        state.m_ime.set_cursor_rect(rect);
        return;
    }

    const NodeId surf = ime_surface_node(state, client);
    if (surf == kInvalidNode) return;
    const Node& node = state.frame.node(surf);
    float rx = node.rect.x, ry = node.rect.y, rw = node.rect.w, rh = node.rect.h;
    const NodeImeState* surface_ime = node_ime(node);
    if (surface_ime && surface_ime->on_cursor_rect) {
        float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
        if (surface_ime->on_cursor_rect(x, y, w, h)) {
            rx = x;
            ry = y;
            rw = w;
            rh = h;
        }
    }
    ime::ImeRect rect;
    rect.x = (float(window_x) + rx) * scale;
    rect.y = (float(window_y) + ry) * scale;
    rect.w = std::max(1.0f, rw) * scale;
    rect.h = std::max(1.0f, rh) * scale;
    state.m_ime.set_cursor_rect(rect);
    if (surface_ime && surface_ime->on_surrounding_text) {
        std::string text;
        uint32_t cursor = 0, anchor = 0;
        if (surface_ime->on_surrounding_text(text, cursor, anchor)) {
            state.m_ime.set_surrounding_text(
                ime::ImeSurroundingText{std::move(text), cursor, anchor});
        }
    }
}

std::string extract_selection_text(const Frame& frame, const TextSelection& sel) {
    if (!sel.active || sel.empty()) return {};
    const NodeId first = std::min(sel.anchor_node, sel.focus_node);
    const NodeId last = std::max(sel.anchor_node, sel.focus_node);
    if (first == kInvalidNode || last >= frame.node_count()) return {};
    std::string out;
    NodeId prev_parent = kInvalidNode;
    bool have_prev = false;
    for (NodeId id = first; id <= last; ++id) {
        const Node& node = frame.node(id);
        if (node.kind == NodeKind::Text) {
            const std::string src = visual_text(node);
            uint32_t begin = 0;
            uint32_t end = uint32_t(src.size());
            if (sel.single_node()) {
                begin = sel.start();
                end = sel.end();
            } else if (id == first) {
                begin = (sel.anchor_node == first) ? sel.anchor : sel.focus;
            } else if (id == last) {
                end = (sel.anchor_node == last) ? sel.anchor : sel.focus;
            }
            begin = std::min(begin, uint32_t(src.size()));
            end = std::min(end, uint32_t(src.size()));
            if (begin < end) {
                if (have_prev && node.parent != prev_parent) out += '\n';
                out.append(src.substr(begin, end - begin));
                prev_parent = node.parent;
                have_prev = true;
            }
        }
        if (id == last) break;
    }
    return out;
}

bool AppState::can_copy_text() const {
    const TextSelection& sel = frame.selection();
    return sel.active && !sel.empty() && sel.anchor_node < frame.node_count() &&
           sel.focus_node < frame.node_count();
}

bool AppState::can_cut_text() const {
    const NodeId node = focused_node(*this);
    return node != kInvalidNode && has_selection(frame, node);
}

bool AppState::can_paste_text() const { return !m_focused_edit.empty(); }

bool AppState::copy_text() {
    if (!m_window || !can_copy_text()) return false;
    const std::string text = selected_text();
    if (text.empty()) return false;
    glfwSetClipboardString(m_window, text.c_str());
    return true;
}

void AppState::set_clipboard_text(const std::string& text) {
    if (m_window) glfwSetClipboardString(m_window, text.c_str());
}

bool AppState::cut_text() {
    if (!can_cut_text()) return false;
    const NodeId node = focused_node(*this);
    auto it = m_edits.find(m_focused_edit);
    if (it == m_edits.end()) return false;
    const std::string text = selected_text();
    if (text.empty()) return false;
    glfwSetClipboardString(m_window, text.c_str());
    erase_selection(*this, node, it->second);
    notify_text_change(*this, node, it->second.text);
    m_dirty = true;
    return true;
}

bool AppState::paste_text() {
    if (!can_paste_text() || !m_window) return false;
    const NodeId node = focused_node(*this);
    if (node == kInvalidNode) return false;
    auto it = m_edits.find(m_focused_edit);
    if (it == m_edits.end()) return false;
    const char* clipboard = glfwGetClipboardString(m_window);
    if (!clipboard || !*clipboard) return false;
    if (has_selection(frame, node)) erase_selection(*this, node, it->second);
    const std::string paste = clipboard_text(clipboard, frame.node(node).multiline);
    it->second.text.insert(it->second.caret, paste);
    it->second.caret += uint32_t(paste.size());
    clear_selection(frame);
    notify_text_change(*this, node, it->second.text);
    m_dirty = true;
    return true;
}

void sync_editable(AppState& state, NodeId id) {
    Node& node = state.frame.node(id);
    if (node.editable) {
        const std::string key = edit_key(state.frame, id);
        auto [it, inserted] = state.m_edits.try_emplace(key);
        AppState::EditState& edit = it->second;
        if (inserted) edit.text = node.text_placeholder ? "" : node.text;
        edit.multiline = node.multiline;

        const bool focused = key == state.m_focused_edit;
        // State-backed editable fields: while unfocused, adopt the freshly
        // built text into the buffer. External changes (presets, sliders, a
        // value prop) and invalid partial input therefore reset on rebuild
        // without changing the node key and dropping focus mid-typing.
        if (node.edit_mirror_text && !focused) {
            const std::string fresh = node.text_placeholder ? std::string{} : node.text;
            if (edit.text != fresh) {
                edit.text = fresh;
                if (edit.caret > edit.text.size())
                    edit.caret = uint32_t(edit.text.size());
                edit.anchor = edit.caret;
            }
        }
        if (focused) state.m_focused_node = id;
        // Keep the component's placeholder while empty/unfocused; once focused
        // or once there is real text, the core-owned edit buffer wins.
        if (focused || !edit.text.empty() || !node.text_placeholder) node.text = edit.text;
        node.focused = focused;
        node.caret = focused ? edit.caret : 0;
        if (node.caret > node.text.size()) node.caret = uint32_t(node.text.size());
        // Mirror the service preedit (or clear it) into the node the renderer
        // reads; unfocused fields drop any stale preedit state.
        ime_sync_edit_preedit(state, id, key);

        TextSelection& selection = state.frame.selection();
        if (selection.anchor_node == id)
            selection.anchor = std::min(selection.anchor, uint32_t(node.text.size()));
        if (selection.focus_node == id)
            selection.focus = std::min(selection.focus, uint32_t(node.text.size()));
        if (selection.single_node() && selection.anchor == selection.focus)
            selection.active = false;
    }
    for (const NodeId child : node.children) sync_editable(state, child);
}

// Keep the caret inside its nearest scroll viewport after a text edit. The
// component deliberately edits a text child inside a scroll container, so this
// is what turns a fixed-height multiline field into a real text area and makes
// a single-line input follow horizontal overflow automatically.
bool ensure_caret_visible(AppState& state, NodeId id) {
    Node& node = state.frame.node(id);
    bool scrolled = false;

    if (node.editable && node.focused) {
        NodeId scroll_id = node.parent;
        while (scroll_id != kInvalidNode &&
               !state.frame.node(scroll_id).style.scroll.enabled) {
            scroll_id = state.frame.node(scroll_id).parent;
        }
        if (scroll_id != kInvalidNode) {
            Node& view = state.frame.node(scroll_id);
            const ScrollAxis axis = view.style.scroll.axis;
            const bool can_y = axis != ScrollAxis::Horizontal && view.scroll_max > 0.0f;
            const bool can_x = axis != ScrollAxis::Vertical && view.scroll_max_x > 0.0f;
            if (can_y || can_x) {
                const float inner_w =
                    std::max(0.0f, node.rect.w - node.style.padding.left -
                                       node.style.padding.right -
                                       node.style.border_width * 2.0f);
                txt::TextProps props = txt::props_from_style(
                    node.style, node.resolved_font_size, node.text);
                props.runs = node.runs;
                const txt::Layout layout =
                    txt::layout(node.font, props, node.text, inner_w);
                if (layout.line_height > 0.0f) {
                    const txt::CaretPosition caret =
                        txt::caret_position(layout, node.caret);
                    const float base_x = node.rect.x + node.style.padding.left +
                                         node.style.border_width + node.style.text_offset_x;
                    const float base_y = node.rect.y + node.style.padding.top +
                                         node.style.border_width + node.style.text_offset_y;
                    if (can_y) {
                        const float caret_top = base_y + caret.y;
                        const float caret_bottom = caret_top + layout.line_height;
                        const float view_top = view.rect.y + view.style.padding.top +
                                               view.style.border_width;
                        const float view_bottom = view.rect.y + view.rect.h -
                                                  view.style.padding.bottom -
                                                  view.style.border_width;
                        float next = view.scroll_offset;
                        if (caret_top < view_top) {
                            next -= view_top - caret_top;
                        } else if (caret_bottom > view_bottom) {
                            next += caret_bottom - view_bottom;
                        }
                        next = std::clamp(next, 0.0f, view.scroll_max);
                        if (std::fabs(next - view.scroll_offset) > 0.01f) {
                            view.scroll_offset = next;
                            state.m_scroll_offsets[view.scroll_key] = next;
                            scrolled = true;
                        }
                    }
                    if (can_x) {
                        const float caret_left = base_x + caret.x;
                        const float caret_right = caret_left + 1.0f;
                        const float view_left = view.rect.x + view.style.padding.left +
                                                view.style.border_width;
                        float gutter = 0.0f;
                        if (view.style.scroll.reserve_space &&
                            view.style.scroll.axis != ScrollAxis::Horizontal &&
                            view.style.scroll.mode != ScrollbarMode::Hidden) {
                            gutter = std::max(view.style.scroll.width,
                                              view.style.scroll.hover_width) +
                                     view.style.scroll.inset + 2.0f;
                        }
                        const float view_right = view.rect.x + view.rect.w -
                                                 view.style.padding.right -
                                                 view.style.border_width - gutter;
                        // Keep the same horizontal padding when the view pans,
                        // like a native input caret keeping its edge margin.
                        const float margin_l = node.style.padding.left;
                        const float margin_r = node.style.padding.right;
                        float next_x = view.scroll_offset_x;
                        if (caret_left < view_left + margin_l) {
                            next_x -= (view_left + margin_l) - caret_left;
                        } else if (caret_right > view_right - margin_r) {
                            next_x += caret_right - (view_right - margin_r);
                        }
                        next_x = std::clamp(next_x, 0.0f, view.scroll_max_x);
                        if (std::fabs(next_x - view.scroll_offset_x) > 0.01f) {
                            view.scroll_offset_x = next_x;
                            state.m_scroll_offsets_x[view.scroll_key] = next_x;
                            scrolled = true;
                        }
                    }
                }
            }
        }
    }

    for (const NodeId child : node.children) {
        if (ensure_caret_visible(state, child)) scrolled = true;
    }
    return scrolled;
}

// Hover is a paint transition, not a rebuild: the node keeps its own start
// time and the renderer blends `style` with `hover_style` from there.
void begin_hover_transition(AppState& state, Node& node, float target) {
    if (!node.has_hover_style) return;

    // Opt-in CSS transitions: each property declared in Element::transition()
    // blends with its own duration, timing and delay. Without transition() the
    // node keeps the hover_clip path or the instant snap below.
    if (state.anim().live() && node.transitions && !node.transitions->specs.empty()) {
        const double now = state.anim().now();
        if (!node.hover_transition) node.hover_transition = std::make_shared<CssHoverTransition>();
        CssHoverTransition& ht = *node.hover_transition;
        Style from = node.style;
        if (ht.active) {
            from = ht.current;
        } else if (node.hover_mix >= 1.0f) {
            from = *node.hover_style;
        }
        const Style target_style = target >= 0.5f ? *node.hover_style : node.style;
        ht.from = from;
        ht.to = target_style;
        ht.current = from;
        ht.start = now;
        ht.duration_ms = anim::transition_total_ms(*node.transitions);
        node.hover_to = target;
        node.hover_start = now;
        if (ht.duration_ms <= 0.0) {
            ht.current = target_style;
            ht.active = false;
            node.hover_from = target;
            node.hover_mix = target;
        } else {
            ht.active = true;
            node.hover_from = 0.0f;
            node.hover_mix = 0.0f;
        }
        state.m_needs_render = true;
        if (ht.active) state.anim().wake_now();
        return;
    }

    // Opt-in smooth hover: a node that declares hover_transition(clip) blends
    // style -> hover_style frame by frame with that clip. Nodes without it
    // keep the instant snap (responsive, and the default for every component
    // that did not ask for a blend).
    if (state.anim().live() && !node.hover_clip.empty()) {
        const double now = state.anim().now();
        float current = node.hover_mix;
        if (node.hover_from != node.hover_to && node.hover_start > 0.0) {
            current = state.anim().mix(node.component, node.hover_clip, node.hover_from,
                                       node.hover_to, node.hover_start);
        }
        node.hover_from = std::clamp(current, 0.0f, 1.0f);
        node.hover_to = target;
        node.hover_start = now;
        node.hover_mix = node.hover_from;
        state.m_needs_render = true;
        state.anim().wake_now();
        return;
    }

    node.hover_from = target;
    node.hover_to = target;
    node.hover_start = state.anim().now();
    node.hover_mix = target;
}

// Hover is only one possible trigger: a node that opted into motion-on-hover
// gets target 1 while the pointer is over it (or one of its ancestors) and 0
// otherwise. This survives a rebuild because it is re-evaluated against the
// new tree instead of relying on a leave callback.
void update_motion_hover(AppState& state, NodeId target) {
    if (!state.anim().live()) return;
    for (NodeId id = 0; id < state.frame.node_count(); ++id) {
        Node& node = state.frame.node(id);
        if (!node.motion_on_hover || node.motion_key.empty()) continue;

        bool hovered = false;
        for (NodeId at = target;
             at != kInvalidNode && at < state.frame.node_count();
             at = state.frame.node(at).parent) {
            if (at == id) {
                hovered = true;
                break;
            }
        }
        // Also trigger when the pointer is over an ancestor (e.g. handle contains
        // the animated dots child).
        if (!hovered) {
            for (NodeId at = id;
                 at != kInvalidNode && at < state.frame.node_count();
                 at = state.frame.node(at).parent) {
                if (at == target) { hovered = true; break; }
            }
        }
        state.anim().set_target(node.motion_key, hovered ? 1.0f : 0.0f);
    }
}

// Press motion: active while the pointer is pressed over the node (or while the
// node is the active splitter/drag target). Re-evaluated each frame so rebuilds
// don't leave it stuck.
void update_motion_press(AppState& state, NodeId target) {
    if (!state.anim().live()) return;
    for (NodeId id = 0; id < state.frame.node_count(); ++id) {
        Node& node = state.frame.node(id);
        if (!node.motion_on_press || node.motion_press_key.empty()) continue;

        bool hovered = false;
        for (NodeId at = target;
             at != kInvalidNode && at < state.frame.node_count();
             at = state.frame.node(at).parent) {
            if (at == id) { hovered = true; break; }
        }
        if (!hovered) {
            for (NodeId at = id;
                 at != kInvalidNode && at < state.frame.node_count();
                 at = state.frame.node(at).parent) {
                if (at == target) { hovered = true; break; }
            }
        }
        bool isSplitter = (state.m_splitter_node == id);
        if (!isSplitter && state.m_splitter_node != kInvalidNode) {
            for (NodeId at = id; at != kInvalidNode && at < state.frame.node_count();
                 at = state.frame.node(at).parent) {
                if (at == state.m_splitter_node) { isSplitter = true; break; }
            }
        }
        const bool pressed = state.m_pressed && (hovered || isSplitter ||
                                                  state.m_drag_node == id ||
                                                  state.m_resize_grip_node == id);
        const bool dragging = state.m_splitter_node == id || state.m_drag_node == id;
        state.anim().set_target(node.motion_press_key, (pressed || dragging) ? 1.0f : 0.0f);
    }
}

// Advances the hover transitions that are still running and asks for a
// repaint while any of them is mid-flight. Paint only: no layout, no rebuild.
void advance_hover(AppState& state) {
    if (!state.anim().live() || !state.anim().due()) return;
    bool any = false;
    const double now = state.anim().now();
    for (const NodeId id : state.m_hover_nodes) {
        if (id >= state.frame.node_count()) continue;
        Node& node = state.frame.node(id);
        if (!node.has_hover_style) continue;
        if (node.hover_transition && node.hover_transition->active && node.transitions) {
            CssHoverTransition& ht = *node.hover_transition;
            const double elapsed_ms = (now - ht.start) * 1000.0;
            bool done = false;
            ht.current = anim::blend_transition_style(ht.from, ht.to, *node.transitions,
                                                      elapsed_ms, &done);
            if (done || elapsed_ms >= ht.duration_ms) {
                ht.current = ht.to;
                ht.active = false;
                node.hover_from = node.hover_to;
                node.hover_mix = node.hover_to;
                node.hover_start = now;
            }
            state.m_needs_render = true;
            if (ht.active) any = true;
            continue;
        }
        if (node.hover_clip.empty()) continue;
        if (node.hover_mix == node.hover_to) continue;
        const anim::Clip* clip = state.anim().clip(node.hover_clip);
        const double duration = clip ? double(clip->duration) : 0.0;
        if (!clip || duration <= 0.0 || now - node.hover_start >= duration) {
            node.hover_mix = node.hover_to;
        } else {
            node.hover_mix = std::clamp(
                state.anim().mix(node.component, node.hover_clip, node.hover_from,
                                 node.hover_to, node.hover_start),
                0.0f, 1.0f);
        }
        state.m_needs_render = true;
        if (node.hover_mix != node.hover_to) any = true;
    }
    if (any) state.anim().schedule_frame(0.0);
}

// Paint-only action motion: sample every node that owns a motion player and
// write its transform into the paint style. No layout, no rebuild.
namespace {

CssBasePaint capture_css_base(const Style& s) {
    CssBasePaint b;
    b.valid = true;
    b.opacity = s.opacity;
    b.bg = s.bg;
    b.text_color = s.text_color;
    b.border_color = s.border_color;
    b.radius = s.radius;
    b.shadows = s.shadows;
    b.effect_kind = s.effect.kind;
    b.effect_blur = s.effect.blur;
    b.anim_offset_x = s.anim_offset_x;
    b.anim_offset_y = s.anim_offset_y;
    b.anim_scale = s.anim_scale;
    b.anim_scale_x = s.anim_scale_x;
    b.anim_scale_y = s.anim_scale_y;
    b.anim_translate_pct_x = s.anim_translate_pct_x;
    b.anim_translate_pct_y = s.anim_translate_pct_y;
    b.anim_rotate_deg = s.anim_rotate_deg;
    b.anim_skew_x_deg = s.anim_skew_x_deg;
    b.anim_skew_y_deg = s.anim_skew_y_deg;
    b.anim_translate_z = s.anim_translate_z;
    b.anim_scale_z = s.anim_scale_z;
    b.anim_rotate_x_deg = s.anim_rotate_x_deg;
    b.anim_rotate_y_deg = s.anim_rotate_y_deg;
    b.anim_perspective_px = s.anim_perspective_px;
    b.gradient = s.gradient;
    b.filter = s.filter;
    b.backdrop_filter = s.backdrop_filter;
    b.clip_path = s.clip_path;
    b.transform_matrix = s.transform_matrix;
    b.transform_matrix_valid = s.transform_matrix_valid;
    return b;
}


uint64_t css_layers_paint_mask(std::span<const anim::CssLayer> layers) {
    uint64_t mask = 0;
    for (const anim::CssLayer& layer : layers) {
        if (!layer.animation) continue;
        for (const anim::Keyframe& frame : layer.animation->keyframes) {
            for (const auto& entry : frame.values) {
                const anim::CssProperty property = entry.first;
                if (property == anim::CssProperty::T ||
                    anim::css_property_is_layout(property)) {
                    continue;
                }
                mask |= 1ull << uint32_t(property);
            }
        }
    }
    return mask;
}

// Restores only the paint fields an active layer can write, so an opacity or
// transform animation never copies the whole 1 KB filter/shadow/clip capture.
void restore_css_base_selected(Style& s, const CssBasePaint& b, uint64_t mask) {
    using P = anim::CssProperty;
    auto has = [&](P p) { return (mask & (1ull << uint32_t(p))) != 0; };
    if (has(P::OffsetX)) s.anim_offset_x = b.anim_offset_x;
    if (has(P::OffsetY)) s.anim_offset_y = b.anim_offset_y;
    if (has(P::Scale)) s.anim_scale = b.anim_scale;
    if (has(P::Opacity)) s.opacity = b.opacity;
    if (has(P::Transform)) {
        s.anim_offset_x = b.anim_offset_x;
        s.anim_offset_y = b.anim_offset_y;
        s.anim_scale = b.anim_scale;
        s.anim_scale_x = b.anim_scale_x;
        s.anim_scale_y = b.anim_scale_y;
        s.anim_translate_pct_x = b.anim_translate_pct_x;
        s.anim_translate_pct_y = b.anim_translate_pct_y;
        s.anim_rotate_deg = b.anim_rotate_deg;
        s.anim_skew_x_deg = b.anim_skew_x_deg;
        s.anim_skew_y_deg = b.anim_skew_y_deg;
        s.anim_translate_z = b.anim_translate_z;
        s.anim_scale_z = b.anim_scale_z;
        s.anim_rotate_x_deg = b.anim_rotate_x_deg;
        s.anim_rotate_y_deg = b.anim_rotate_y_deg;
        s.anim_perspective_px = b.anim_perspective_px;
        s.transform_matrix = b.transform_matrix;
        s.transform_matrix_valid = b.transform_matrix_valid;
    }
    if (has(P::BackgroundColor)) s.bg = b.bg;
    if (has(P::Color)) s.text_color = b.text_color;
    if (has(P::BorderColor)) s.border_color = b.border_color;
    if (has(P::BorderRadius)) s.radius = b.radius;
    if (has(P::BoxShadow)) s.shadows = b.shadows;
    if (has(P::Filter)) s.filter = b.filter;
    if (has(P::BackdropFilter)) s.backdrop_filter = b.backdrop_filter;
    if (has(P::Filter) || has(P::BackdropFilter)) {
        s.effect.kind = b.effect_kind;
        s.effect.blur = b.effect_blur;
    }
    if (has(P::BackgroundImage)) s.gradient = b.gradient;
    if (has(P::ClipPath)) s.clip_path = b.clip_path;
}

uint64_t mix_hash(uint64_t h, uint64_t v) {
    h ^= v + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    return h;
}

uint64_t hash_float(uint64_t h, float f) {
    uint32_t u;
    std::memcpy(&u, &f, sizeof(u));
    return mix_hash(h, u);
}

uint64_t hash_color(uint64_t h, Color c) {
    return mix_hash(h, uint64_t(c.r) | (uint64_t(c.g) << 8) | (uint64_t(c.b) << 16) |
                           (uint64_t(c.a) << 24));
}

void hash_filter_list(uint64_t& h, const FilterList& fl) {
    h = mix_hash(h, uint64_t(fl.count));
    for (int i = 0; i < fl.count && i < kMaxFilterOps; ++i) {
        const FilterOp& op = fl.ops[i];
        h = mix_hash(h, uint64_t(op.kind));
        h = hash_float(h, op.amount);
        h = hash_float(h, op.dx);
        h = hash_float(h, op.dy);
        h = hash_float(h, op.blur);
        h = hash_color(h, op.color);
    }
}

void hash_clip_path(uint64_t& h, const ClipPath& cp) {
    h = mix_hash(h, uint64_t(cp.kind));
    if (cp.kind == ClipPathKind::None) return;
    for (int i = 0; i < 4; ++i) {
        h = hash_float(h, cp.inset[i].value);
        h = mix_hash(h, cp.inset[i].percent ? 1u : 0u);
    }
    auto len = [&](const ClipLength& l) {
        h = hash_float(h, l.value);
        h = mix_hash(h, l.percent ? 1u : 0u);
    };
    len(cp.cx); len(cp.cy); len(cp.rx); len(cp.ry);
    h = mix_hash(h, uint64_t(cp.point_count));
    for (int i = 0; i < cp.point_count && i < kMaxClipPolygonPoints; ++i) {
        len(cp.points[i].x);
        len(cp.points[i].y);
    }
}

// Compact paint signature for motion sampling: compare a 64-bit hash instead
// of copying ShadowStack/FilterList/ClipPath/Mat4 per node per frame.
uint64_t animated_paint_hash(const Style& s) {
    uint64_t h = 1469598103934665603ull;
    h = hash_float(h, s.opacity);
    h = hash_color(h, s.bg);
    h = hash_color(h, s.text_color);
    h = hash_color(h, s.border_color);
    h = hash_float(h, s.radius.tl); h = hash_float(h, s.radius.tr);
    h = hash_float(h, s.radius.br); h = hash_float(h, s.radius.bl);
    h = mix_hash(h, uint64_t(std::max(0, s.shadows.count)));
    for (int i = 0; i < s.shadows.count && i < kMaxShadowLayers; ++i) {
        const ShadowLayer& l = s.shadows.layers[i];
        h = hash_float(h, l.dx); h = hash_float(h, l.dy);
        h = hash_float(h, l.blur); h = hash_float(h, l.spread);
        h = hash_float(h, l.spread_x); h = hash_float(h, l.spread_y);
        h = hash_float(h, l.intensity); h = hash_float(h, l.opacity);
        h = hash_color(h, l.color);
    }
    h = mix_hash(h, uint64_t(s.effect.kind));
    h = hash_float(h, s.effect.blur);
    h = hash_float(h, s.anim_offset_x); h = hash_float(h, s.anim_offset_y);
    h = hash_float(h, s.anim_scale);
    h = hash_float(h, s.anim_scale_x); h = hash_float(h, s.anim_scale_y);
    h = hash_float(h, s.anim_translate_pct_x);
    h = hash_float(h, s.anim_translate_pct_y);
    h = hash_float(h, s.anim_rotate_deg);
    h = hash_float(h, s.anim_skew_x_deg); h = hash_float(h, s.anim_skew_y_deg);
    h = hash_float(h, s.anim_translate_z); h = hash_float(h, s.anim_scale_z);
    h = hash_float(h, s.anim_rotate_x_deg); h = hash_float(h, s.anim_rotate_y_deg);
    h = hash_float(h, s.anim_perspective_px);
    hash_filter_list(h, s.filter);
    hash_filter_list(h, s.backdrop_filter);
    hash_clip_path(h, s.clip_path);
    h = mix_hash(h, s.transform_matrix_valid ? 1u : 0u);
    if (s.transform_matrix_valid) {
        for (int i = 0; i < 16; ++i) h = hash_float(h, s.transform_matrix.m[i]);
    }
    h = mix_hash(h, s.gradient.enabled ? 1u : 0u);
    if (s.gradient.enabled) {
        h = hash_float(h, s.gradient.angle);
        h = hash_color(h, s.gradient.from);
        h = hash_color(h, s.gradient.to);
    }
    return h;
}

} // namespace

void collect_motion_nodes(AppState& state) {
    state.m_motion_nodes.clear();
    state.m_hover_nodes.clear();
    for (NodeId id = 0; id < state.frame.node_count(); ++id) {
        const Node& node = state.frame.node(id);
        if (!node.motion_key.empty() || !node.motion_alt_key.empty() ||
            !node.motion_press_key.empty() || !node.motion_click_key.empty()) {
            state.m_motion_nodes.push_back(id);
        }
        if (node.has_hover_style) state.m_hover_nodes.push_back(id);
    }
}

void advance_motion(AppState& state, bool force = false) {
    if (!state.anim().live()) return;
    if (!force && !state.m_motion_force && !state.anim().due()) return;
    state.m_motion_force = false;
    bool visible = false;
    bool layout_dirty_any = false;

    const auto apply_step = [](const AnimStep& step, float& offset_x, float& offset_y,
                               float& anim_scale, float& opacity, bool& playing) {
        if (!step.clip()) return;
        if (step.clip()->direct) {
            // Direct clips publish absolute values over the clip phase.
            offset_x += step.channel("offset_x", 0.0f);
            offset_y += step.channel("offset_y", 0.0f);
            anim_scale *= step.channel("scale", 1.0f);
            const float op = step.channel("opacity", -1.0f);
            if (op >= 0.0f) opacity = op;
        } else {
            const float t = step.t();
            const float scale = step.channel("scale", 1.0f);
            offset_x += step.channel("offset_x", 0.0f) * t;
            offset_y += step.channel("offset_y", 0.0f) * t;
            anim_scale *= 1.0f + (scale - 1.0f) * t;
            // Sample opacity at the player's eased progress, not at the raw
            // phase: a settled player reports phase 1.0 even when its target
            // is 0, which used to paint the clip's final opacity at rest.
            const float op = step.clip()->sample("opacity", t, -1.0f);
            if (op >= 0.0f) opacity = op;
        }
        if (step.playing()) playing = true;
    };

    for (const NodeId id : state.m_motion_nodes) {
        if (id >= state.frame.node_count()) continue;
        Node& node = state.frame.node(id);
        if (node.motion_key.empty() && node.motion_alt_key.empty() &&
            node.motion_press_key.empty() && node.motion_click_key.empty()) {
            continue;
        }
        // Paint/motion visibility gate: off-screen (or clipped/scroll-hidden)
        // players are not sampled or touched, so they do not wake the host or
        // force frames. They resume on the first frame they become visible.
        if (!paint::node_paint_visible(state.frame, id)) continue;

        const uint64_t previous = animated_paint_hash(node.style);
        AnimStep primary;
        AnimStep alt;
        AnimStep press;
        AnimStep click;
        const bool has_primary = !node.motion_key.empty();
        const bool has_alt = !node.motion_alt_key.empty();
        const bool has_press = !node.motion_press_key.empty();
        const bool has_click = !node.motion_click_key.empty();
        if (has_primary) {
            state.anim().touch(node.motion_key);
            primary = state.anim().sample(node.motion_key);
        }
        if (has_alt) {
            state.anim().touch(node.motion_alt_key);
            alt = state.anim().sample(node.motion_alt_key);
        }
        bool press_apply = false;
        if (has_press) {
            state.anim().touch(node.motion_press_key);
            press = state.anim().sample(node.motion_press_key);
            if (press.clip()) {
                if (press.is_css()) {
                    press_apply = press.css_apply();
                } else {
                    const float tgt = state.anim().target(node.motion_press_key);
                    const float t = press.t();
                    // Only apply press motion while it is active or settling
                    // back. Nodes with no other motion (e.g. capsule) always
                    // apply their rest opacity so they disappear once released.
                    const bool hasMotion =
                        !node.motion_key.empty() || !node.motion_alt_key.empty();
                    press_apply = tgt > 0.0f || t > 0.0001f || !hasMotion;
                }
            }
        }
        if (has_click) {
            state.anim().touch(node.motion_click_key);
            click = state.anim().sample(node.motion_click_key);
        }

        const auto is_css_step = [](const AnimStep& step) {
            return step.clip() && step.is_css();
        };
        const bool any_css_clip = is_css_step(primary) || is_css_step(alt) ||
                                  is_css_step(press) || is_css_step(click);
        float offset_x = 0.0f, offset_y = 0.0f, anim_scale = 1.0f;
        float opacity = -1.0f;
        bool playing = false;
        bool applied_v1 = false;
        bool node_layout_dirty = false;
        // At most four CSS slots per node (primary/alt/press/click), so a
        // fixed stack buffer removes the per-node vector allocation.
        std::array<anim::CssLayer, 4> layers{};
        int layer_count = 0;
        const auto layer_span = [&]() {
            return std::span<const anim::CssLayer>(layers.data(), size_t(layer_count));
        };

        const auto dispatch_css_events = [&](const AnimStep& step, int slot) {
            if (!node.animation_event_cb || !step.is_css() || !step.clip() || !step.clip()->css)
                return;
            const anim::AnimationSpec& spec =
                step.css_spec() ? *step.css_spec() : step.clip()->css->spec;
            const anim::CssPhase phase =
                anim::compute_css_phase(spec, step.css_local_ms(), step.css_loop());
            const bool timeline_driven = spec.timeline.type != anim::TimelineType::Time;
            anim::track_css_events(node.motion_event_trackers[slot], step.key(),
                                   step.clip()->id, spec, phase, step.css_local_ms(),
                                   state.anim().now() * 1000.0, timeline_driven,
                                   node.animation_event_cb);
        };

        const auto consume = [&](const AnimStep& step, bool allowed, int slot) {
            if (!step.clip() || !allowed) return;
            if (step.is_css()) {
                dispatch_css_events(step, slot);
                if (step.css_apply() && step.clip()->css) {
                    anim::CssLayer layer;
                    layer.animation = step.clip()->css.get();
                    layer.local_time_ms = step.css_local_ms();
                    layer.loop_override = step.css_loop();
                    layer.spec_override = step.css_spec().get();
                    const anim::AnimationSpec& spec =
                        step.css_spec() ? *step.css_spec() : step.clip()->css->spec;
                    if (spec.timeline.type != anim::TimelineType::Time) {
                        float progress = 0.0f;
                        if (anim::resolve_css_timeline_progress(
                                state.frame, id, spec.timeline, spec.range_start,
                                spec.range_end, &progress)) {
                            layer.timeline_driven = true;
                            layer.timeline_progress = progress;
                        }
                    }
                    if (layer_count < int(layers.size())) layers[size_t(layer_count++)] = layer;
                }
                if (step.playing()) playing = true;
                return;
            }
            apply_step(step, offset_x, offset_y, anim_scale, opacity, playing);
            applied_v1 = true;
        };

        consume(primary, has_primary, 0);
        consume(alt, has_alt, 1);
        consume(press, press_apply, 2);
        consume(click, has_click, 3);

        const uint64_t css_mask =
            layer_count > 0 ? css_layers_paint_mask(layer_span()) : ~0ull;
        auto base_it = state.m_css_bases.find(id);
        if (any_css_clip || base_it != state.m_css_bases.end()) {
            if (base_it == state.m_css_bases.end()) {
                base_it = state.m_css_bases.emplace(id, capture_css_base(node.style)).first;
            }
            restore_css_base_selected(node.style, base_it->second, css_mask);
        }
        if (applied_v1) {
            node.style.anim_offset_x = offset_x;
            node.style.anim_offset_y = offset_y;
            node.style.anim_scale = anim_scale;
            if (opacity >= 0.0f) node.style.opacity = opacity;
        }
        bool parent_relayout = false;
        if (layer_count > 0) {
            const anim::CssPaintSample result =
                anim::apply_css_layers_paint_only_into(layer_span(), node.style);
            if (result.any_active) playing = true;
            if (anim::css_layers_have_layout(layer_span())) {
                if (!node.css_layout_base.valid)
                    node.css_layout_base = anim::capture_css_layout_base(node);
                Style layout_base = node.style;
                anim::restore_css_layout_base(layout_base, node.css_layout_base);
                anim::CssLengthContext ctx = anim::css_length_context_for_node(state.frame, id);
                ctx.auto_w = node.css_layout_base.auto_w;
                ctx.auto_h = node.css_layout_base.auto_h;
                const Style before_layout = node.style;
                const anim::CssLayoutSampleResult sampled = anim::sample_css_layout_layers(
                    layer_span(), layout_base, ctx, ctx.reference_w, ctx.reference_h);
                anim::copy_css_layout_properties(node.style, sampled.style);
                if (sampled.any_active) playing = true;
                if (!anim::style_layout_equal(before_layout, node.style)) {
                    node_layout_dirty = true;
                    parent_relayout = anim::css_layers_need_parent_relayout(layer_span());
                    visible = true;
                }
            }
        }
        if (!node_layout_dirty && node.css_layout_base.valid) {
            const Style before_layout = node.style;
            anim::restore_css_layout_base(node.style, node.css_layout_base);
            if (!anim::style_layout_equal(before_layout, node.style)) {
                node_layout_dirty = true;
                visible = true;
            }
        }
        if (node_layout_dirty) {
            const NodeId parent = node.parent;
            if (parent_relayout && parent != kInvalidNode && parent < state.frame.node_count() &&
                !state.frame.node(parent).css_layout_base.valid) {
                state.frame.node(parent).layout_dirty = true;
            } else {
                node.layout_dirty = true;
            }
            layout_dirty_any = true;
        }

        // A rebuilt node starts neutral, so an idle player still has to be
        // written back once; only repaint when the sampled paint changed.
        (void)playing;
        if (animated_paint_hash(node.style) != previous) visible = true;
    }
    if (layout_dirty_any) {
        if (!layout::relayout_dirty(state.frame, state.frame.root(), state.m_scale)) {
            layout::compute(state.frame, state.frame.root(), state.frame.viewport().w,
                            state.frame.viewport().h, state.m_scale);
        }
        state.m_needs_render = true;
    }
    if (visible) state.m_needs_render = true;
}

// General CSS transitions: `Element::transition(css)` interpolates any
// animatable property change between rebuilt frames (hover keeps its own path).
void apply_transitions_after_build(AppState& state) {
    if (!state.anim().live()) return;
    const double now_ms = state.anim().now() * 1000.0;
    for (NodeId id = 0; id < state.frame.node_count(); ++id) {
        Node& node = state.frame.node(id);
        if (!node.transitions || node.transitions->specs.empty() || node.has_hover_style)
            continue;
        const std::string key = anim::transition_node_key(state.frame, id);
        const anim::CssEventSink sink = [&node](const anim::CssEvent& ev) {
            if (node.animation_event_cb) node.animation_event_cb(ev);
        };
        state.m_transitions.update(key, node.style, node.transitions, now_ms, sink);
        Style blended;
        const bool active = state.m_transitions.sample(key, blended, now_ms, sink);
        node.style = blended;
        if (active) {
            state.m_needs_render = true;
            if (node.parent != kInvalidNode && node.parent < state.frame.node_count())
                node.layout_dirty = true;
            else
                node.layout_dirty = true;
        }
    }
    if (state.m_transitions.any_active()) {
        layout::relayout_dirty(state.frame, state.frame.root(), state.m_scale);
        state.anim().wake_now();
    }
}

void advance_transitions(AppState& state) {
    if (!state.anim().live() || state.m_transitions.empty()) return;
    if (!state.anim().due()) return;
    const double now_ms = state.anim().now() * 1000.0;
    bool any_layout = false;
    bool any_active = false;
    for (NodeId id = 0; id < state.frame.node_count(); ++id) {
        Node& node = state.frame.node(id);
        if (!node.transitions || node.has_hover_style) continue;
        if (!node.motion_key.empty() || !node.motion_alt_key.empty() ||
            !node.motion_press_key.empty() || !node.motion_click_key.empty())
            continue;
        if (!paint::node_paint_visible(state.frame, id)) continue;
        const std::string key = anim::transition_node_key(state.frame, id);
        if (!state.m_transitions.active(key) &&
            state.m_transitions.target_of(key) == nullptr)
            continue;
        const anim::CssEventSink sink = [&node](const anim::CssEvent& ev) {
            if (node.animation_event_cb) node.animation_event_cb(ev);
        };
        Style blended;
        const bool active = state.m_transitions.sample(key, blended, now_ms, sink);
        const Style before_layout = node.style;
        bool layout_changed =
            !node.css_layout_base.valid &&
            anim::style_layout_equal(before_layout, blended) == false;
        if (!anim::style_layout_equal(before_layout, blended)) {
            if (!node.css_layout_base.valid)
                node.css_layout_base = anim::capture_css_layout_base(node);
            anim::copy_css_layout_properties(node.style, blended);
            layout_changed = true;
            any_layout = true;
        }
        // Copy all non-layout paint fields too (filters/colors/transform...).
        Style updated = node.style;
        for (const anim::CssProperty property : anim::css_animatable_properties()) {
            if (anim::css_property_is_layout(property)) continue;
            anim::write_css_property(updated, property,
                                     anim::read_css_property(blended, property));
        }
        node.style = updated;
        if (active) { state.m_needs_render = true; any_active = true; }
        if (layout_changed) {
            node.layout_dirty = true;
            state.m_needs_render = true;
        }
    }
    if (any_active || state.m_transitions.any_active()) state.anim().schedule_frame(0.0);
    if (any_layout) {
        if (!layout::relayout_dirty(state.frame, state.frame.root(), state.m_scale)) {
            layout::compute(state.frame, state.frame.root(), state.frame.viewport().w,
                            state.frame.viewport().h, state.m_scale);
        }
    }
}

void advance_flip(AppState& state) {
    if (state.frame.root() == kInvalidNode) return;
    if (!state.frame.has_layout_transition() && state.m_flip.active_count() == 0) return;
    if (!state.anim().due()) return;
    const double now_ms = state.anim().now() * 1000.0;
    if (state.m_flip.advance(state.frame, now_ms)) {
        state.m_needs_render = true;
        state.anim().schedule_frame(0.0);
    }
}

// Hover feedback is driven by the same per-run regions as click handling.
int window_resize_edges(AppState& state) {
    if (state.window_native_titlebar()) return 0;
    if (state.window_is_maximized()) return 0;
    const float margin = 8.0f;
    const float w = state.width();
    const float h = state.height();
    if (w <= 0.0f || h <= 0.0f) return 0;
    int edges = 0;
    if (state.m_mouse_x <= margin) edges |= 4;          // left
    if (state.m_mouse_x >= w - margin) edges |= 8;     // right
    if (state.m_mouse_y <= margin) edges |= 1;          // top
    if (state.m_mouse_y >= h - margin) edges |= 2;     // bottom
    if (edges == 0) return 0;
    // UI elements under the pointer always win so titlebar buttons / controls
    // remain clickable even at the window corner.
    if (input::resize_grip_at(state.frame, state.m_mouse_x, state.m_mouse_y) != kInvalidNode)
        return 0;
    if (input::clickable_at(state.frame, state.m_mouse_x, state.m_mouse_y) != kInvalidNode)
        return 0;
    if (const NodeId ds = input::drag_source_at(state.frame, state.m_mouse_x, state.m_mouse_y);
        ds != kInvalidNode && ds < state.frame.node_count() &&
        state.frame.node(ds).drag_key != "window")
        return 0;
    if (input::link_at(state.frame, state.m_mouse_x, state.m_mouse_y) != nullptr)
        return 0;
    return edges;
}

void update_cursor(AppState& state) {
    // Autoscroll keeps a real, theme-provided cursor: the vertical resize
    // arrow GLFW loads from the OS cursor theme. Nothing is drawn by hand.
    if (state.m_autoscroll_active) {
        if (state.m_window) {
            glfwSetCursor(state.m_window,
                          standard_cursor(state.m_resize_v_cursor, GLFW_VRESIZE_CURSOR));
        }
        return;
    }
    if (state.m_window_resizing) {
        // Keep the resize cursor for the whole gesture.
        GLFWcursor* cursor = nullptr;
        const int e = state.m_window_resize_edges_active;
        GLFWcursor* nwse = standard_cursor(state.m_resize_nwse_cursor, GLFW_RESIZE_NWSE_CURSOR);
        GLFWcursor* nesw = standard_cursor(state.m_resize_nesw_cursor, GLFW_RESIZE_NESW_CURSOR);
        GLFWcursor* horz = standard_cursor(state.m_resize_h_cursor, GLFW_HRESIZE_CURSOR);
        GLFWcursor* vert = standard_cursor(state.m_resize_v_cursor, GLFW_VRESIZE_CURSOR);
        if ((e & 1) && (e & 4)) cursor = nwse ? nwse : horz;
        else if ((e & 2) && (e & 8)) cursor = nwse ? nwse : horz;
        else if ((e & 1) && (e & 8)) cursor = nesw ? nesw : vert;
        else if ((e & 2) && (e & 4)) cursor = nesw ? nesw : vert;
        else if (e & (4 | 8)) cursor = horz;
        else if (e & (1 | 2)) cursor = vert;
        glfwSetCursor(state.m_window, cursor);
        return;
    }
    if (!state.m_window || state.frame.root() == kInvalidNode) return;

    int kind = 0;
    if (!state.m_pointer_inside) {
        // Outside the window nothing under the last known pointer is live,
        // and stale resize edges must not gate the next press anywhere.
        state.m_window_resize_edges = 0;
    } else if (devtools::detail::picking()) {
        // The picker keeps a crosshair whatever is underneath it.
        kind = 5;
    } else if (const int wre = window_resize_edges(state)) {
        state.m_window_resize_edges = wre;
        if ((wre & 1) && (wre & 4)) kind = 6;       // top-left  -> nwse
        else if ((wre & 2) && (wre & 8)) kind = 6;   // bottom-right -> nwse
        else if ((wre & 1) && (wre & 8)) kind = 7;   // top-right -> nesw
        else if ((wre & 2) && (wre & 4)) kind = 7;   // bottom-left -> nesw
        else if (wre & (4 | 8)) kind = 3;            // horizontal
        else kind = 4;                                // vertical
    } else {
        state.m_window_resize_edges = 0;
        // Scrollbars are painted chrome on top of the scroll viewport; their
        // lane wins over the content under it so the cursor follows the
        // scroll node's own Cursor override (Arrow by default) instead of an
        // I-beam inherited from a focusable editor surface.
        NodeId scrollbar_hit = input::scrollbar_at(
            state.frame, state.m_mouse_x, state.m_mouse_y);
        if (scrollbar_hit == kInvalidNode) {
            scrollbar_hit = input::scrollbar_x_at(state.frame, state.m_mouse_x,
                                                 state.m_mouse_y);
        }
        if (input::resize_grip_at(state.frame, state.m_mouse_x, state.m_mouse_y) !=
                kInvalidNode) {
            kind = 3;
        } else if (const NodeId sp = input::splitter_at(state.frame, state.m_mouse_x,
                                                        state.m_mouse_y);
                   sp != kInvalidNode) {
            kind = (state.frame.node(sp).split_axis == FlexDirection::Row) ? 3 : 4;
        } else if (scrollbar_hit != kInvalidNode) {
            kind = 0; // arrow unless the scroll node forces another shape
        } else if (const NodeId shit = input::hit_test(state.frame, state.m_mouse_x,
                                                      state.m_mouse_y);
                   shit != kInvalidNode && surface_ancestor(state, shit) != kInvalidNode) {
            kind = 2; // I-beam over a focusable surface (editor & friends).
        } else if (const NodeId etext = input::text_at(state.frame, state.m_mouse_x,
                                                       state.m_mouse_y);
                   etext != kInvalidNode && state.frame.node(etext).editable) {
            kind = 2; // I-beam: an editable field on top owns the pointer.
        } else if (input::link_at(state.frame, state.m_mouse_x, state.m_mouse_y) != nullptr ||
                   input::clickable_at(state.frame, state.m_mouse_x, state.m_mouse_y) !=
                       kInvalidNode) {
            kind = 1;
        } else if (const NodeId ds = input::drag_source_at(state.frame, state.m_mouse_x,
                                                           state.m_mouse_y);
                   ds != kInvalidNode && ds < state.frame.node_count() &&
                   state.frame.node(ds).drag_key != "window") {
            kind = 1;
        } else if (const NodeId text = input::text_at(state.frame, state.m_mouse_x,
                                                      state.m_mouse_y);
                   text != kInvalidNode &&
                   (state.frame.node(text).editable ||
                    !state.frame.node(text).has_hover_style)) {
            // A button draws its label as text, but that label is chrome: only real
            // document text and editable fields ask for the I-beam.
            kind = 2;
        }
        // The node under the pointer has the last word: a shape it forces, or
        // shapes it disables (Element::cursor / disable_cursor). Window edges
        // and the devtools picker above are the host's own and stay as they are.
        static constexpr Cursor kShapes[] = {Cursor::Arrow,      Cursor::Hand,
                                             Cursor::IBeam,      Cursor::ResizeH,
                                             Cursor::ResizeV,    Cursor::Crosshair,
                                             Cursor::ResizeNWSE, Cursor::ResizeNESW,
                                             Cursor::Hidden};
        const NodeId hit = scrollbar_hit != kInvalidNode
                               ? scrollbar_hit
                               : input::hit_test(state.frame, state.m_mouse_x,
                                                 state.m_mouse_y);
        const Cursor shape = input::resolve_cursor(state.frame, hit, kShapes[kind]);
        for (int i = 0; i < int(std::size(kShapes)); ++i) {
            if (kShapes[i] == shape) kind = i;
        }
    }
    if (kind == state.m_cursor_kind) return;
    state.m_cursor_kind = kind;

    // Hidden is an input mode, not a shape: switch it only on change.
    const bool hide = kind == 8;
    if (hide != state.m_cursor_hidden) {
        glfwSetInputMode(state.m_window, GLFW_CURSOR, hide ? GLFW_CURSOR_HIDDEN : GLFW_CURSOR_NORMAL);
        state.m_cursor_hidden = hide;
    }

    GLFWcursor* cursor = nullptr;
    if (kind == 1) cursor = standard_cursor(state.m_hand_cursor, GLFW_HAND_CURSOR);
    else if (kind == 2) cursor = standard_cursor(state.m_ibeam_cursor, GLFW_IBEAM_CURSOR);
    else if (kind == 3) cursor = standard_cursor(state.m_resize_h_cursor, GLFW_HRESIZE_CURSOR);
    else if (kind == 4) cursor = standard_cursor(state.m_resize_v_cursor, GLFW_VRESIZE_CURSOR);
    else if (kind == 5) cursor = standard_cursor(state.m_crosshair_cursor, GLFW_CROSSHAIR_CURSOR);
    else if (kind == 6) {
        GLFWcursor* nwse = standard_cursor(state.m_resize_nwse_cursor, GLFW_RESIZE_NWSE_CURSOR);
        cursor = nwse ? nwse : standard_cursor(state.m_resize_h_cursor, GLFW_HRESIZE_CURSOR);
    } else if (kind == 7) {
        GLFWcursor* nesw = standard_cursor(state.m_resize_nesw_cursor, GLFW_RESIZE_NESW_CURSOR);
        cursor = nesw ? nesw : standard_cursor(state.m_resize_v_cursor, GLFW_VRESIZE_CURSOR);
    }
    glfwSetCursor(state.m_window, cursor);
}

void start_autoscroll(AppState& state, NodeId node) {
    if (node == kInvalidNode || node >= state.frame.node_count()) return;
    Node& target = state.frame.node(node);
    if (!target.style.scroll.enabled) return;
    state.m_autoscroll_active = true;
    state.m_autoscroll_node = node;
    state.m_autoscroll_scroll_key = target.scroll_key;
    state.m_autoscroll_anchor_x = state.m_mouse_x;
    state.m_autoscroll_anchor_y = state.m_mouse_y;
    // The middle button is not a click or a drag: drop whatever gesture was
    // in flight and keep focus where it was.
    state.m_pressed = false;
    state.m_drag.reset();
    clear_selection(state.frame);
    state.m_needs_render = true;
    update_cursor(state);
}

void stop_autoscroll(AppState& state) {
    if (!state.m_autoscroll_active) return;
    state.m_autoscroll_active = false;
    state.m_autoscroll_node = kInvalidNode;
    state.m_autoscroll_scroll_key.clear();
    state.m_cursor_kind = -1;
    if (!state.m_scroll_active) {
        state.m_scroll_last_time = 0.0;
        state.m_scroll_next_time = 0.0;
    }
    state.m_needs_render = true;
    if (state.m_window) update_cursor(state);
}

// One autoscroll step: the distance from the anchor sets the speed, so moving
// further up/down scrolls faster. The existing smooth-scroll loop eases the
// target, which keeps the motion continuous without rebuilding the tree.
void apply_autoscroll(AppState& state, float dt) {
    if (!state.m_autoscroll_active) return;
    NodeId target = kInvalidNode;
    if (!state.m_autoscroll_scroll_key.empty()) {
        for (NodeId i = 0; i < NodeId(state.frame.node_count()); ++i) {
            if (state.frame.node(i).scroll_key == state.m_autoscroll_scroll_key) {
                target = i;
                break;
            }
        }
    }
    if (target == kInvalidNode && state.m_autoscroll_node < state.frame.node_count() &&
        state.frame.node(state.m_autoscroll_node).style.scroll.enabled) {
        target = state.m_autoscroll_node;
    }
    if (target == kInvalidNode) {
        stop_autoscroll(state);
        return;
    }
    state.m_autoscroll_node = target;
    Node& node = state.frame.node(target);
    const float dy = state.m_mouse_y - state.m_autoscroll_anchor_y;
    constexpr float kDeadzone = 10.0f;
    float velocity = 0.0f;
    if (std::fabs(dy) > kDeadzone) {
        velocity = std::copysign((std::fabs(dy) - kDeadzone) * 18.0f, dy);
        velocity = std::clamp(velocity, -6000.0f, 6000.0f);
    }
    if (velocity != 0.0f && node.scroll_max > 0.0f) {
        const float base = node.scroll_animating ? node.scroll_target : node.scroll_offset;
        node.scroll_target = std::clamp(base + velocity * dt, 0.0f, node.scroll_max);
        node.scroll_animating = node.scroll_target != node.scroll_offset;
        if (!node.scroll_key.empty()) state.m_scroll_targets[node.scroll_key] = node.scroll_target;
    }
}

void update_hover(AppState& state) {
    if (!state.m_window || state.frame.root() == kInvalidNode) return;

    const NodeId scrollbar =
        state.m_pointer_inside ? input::scrollbar_at(state.frame, state.m_mouse_x, state.m_mouse_y)
                               : kInvalidNode;
    if (scrollbar != state.m_scrollbar_hover_node) {
        if (state.m_scrollbar_hover_node != kInvalidNode &&
            state.m_scrollbar_hover_node < state.frame.node_count()) {
            state.frame.node(state.m_scrollbar_hover_node).scrollbar_hovered = false;
        }
        if (scrollbar != kInvalidNode) state.frame.node(scrollbar).scrollbar_hovered = true;
        state.m_scrollbar_hover_node = scrollbar;
        state.m_needs_render = true;
    }

    // The horizontal bar expands on its own, so hovering it must not also light
    // up the vertical one of the same viewport.
    const NodeId scrollbar_x =
        state.m_pointer_inside ? input::scrollbar_x_at(state.frame, state.m_mouse_x, state.m_mouse_y)
                               : kInvalidNode;
    if (scrollbar_x != state.m_scrollbar_x_hover_node) {
        if (state.m_scrollbar_x_hover_node != kInvalidNode &&
            state.m_scrollbar_x_hover_node < state.frame.node_count()) {
            state.frame.node(state.m_scrollbar_x_hover_node).scrollbar_x_hovered = false;
        }
        if (scrollbar_x != kInvalidNode) {
            state.frame.node(scrollbar_x).scrollbar_x_hovered = true;
        }
        state.m_scrollbar_x_hover_node = scrollbar_x;
        state.m_needs_render = true;
    }

    const NodeId scroll_container =
        state.m_pointer_inside ? input::scroll_at(state.frame, state.m_mouse_x, state.m_mouse_y)
                               : kInvalidNode;
    if (scroll_container != state.m_scroll_container_hover_node) {
        if (state.m_scroll_container_hover_node != kInvalidNode &&
            state.m_scroll_container_hover_node < state.frame.node_count()) {
            state.frame.node(state.m_scroll_container_hover_node).scroll_container_hovered = false;
        }
        state.m_scroll_container_hover_node = scroll_container;
        state.m_needs_render = true;
    }
    if (state.m_scroll_container_hover_node != kInvalidNode) {
        if (state.m_scroll_container_hover_node < state.frame.node_count()) {
            Node& sc = state.frame.node(state.m_scroll_container_hover_node);
            const bool inside =
                state.m_pointer_inside && sc.rect.contains(state.m_mouse_x, state.m_mouse_y);
            sc.scroll_container_hovered = inside;
            if (!inside) {
                state.m_scroll_container_hover_node = kInvalidNode;
                state.m_needs_render = true;
            }
        } else {
            state.m_scroll_container_hover_node = kInvalidNode;
        }
    }

    // A pointer that left the window stops hovering whatever it was last over:
    // otherwise a paint-only lift stays raised until the cursor comes back and
    // crosses a different node.
    NodeId target = kInvalidNode;
    if (state.m_pointer_inside &&
        input::link_at(state.frame, state.m_mouse_x, state.m_mouse_y) == nullptr) {
        // An editable field on top is the hover target even though it declares
        // no hover style: falling through to hover_at would light whatever
        // paints beneath it (a card under a floating search box).
        const NodeId top = input::text_at(state.frame, state.m_mouse_x, state.m_mouse_y);
        target = (top != kInvalidNode && state.frame.node(top).editable)
                     ? top
                     : input::hover_at(state.frame, state.m_mouse_x, state.m_mouse_y);
    }
    // Motion press state can change without the hover target changing (press /
    // release on the same handle), so re-evaluate it every frame regardless of
    // whether the hover target moved.
    update_motion_hover(state, target);
    update_motion_press(state, target);

    // Hover follows the ancestor chain, like CSS :hover: the target is the
    // deepest hoverable, but every ancestor up to the root is hovered too, so
    // a container's hover style and enter/leave handlers fire from anywhere
    // inside it (a message row revealing its actions, a card highlight).
    // Moving between descendants of a common ancestor fires nothing on it.
    const auto chain_of = [&state](NodeId id) {
        std::vector<NodeId> chain;
        for (NodeId at = id; at != kInvalidNode && at < state.frame.node_count();) {
            chain.push_back(at);
            const NodeId parent = state.frame.node(at).parent;
            if (parent == at) break;
            at = parent;
        }
        return chain;
    };
    const auto in_chain = [](const std::vector<NodeId>& chain, NodeId id) {
        return std::find(chain.begin(), chain.end(), id) != chain.end();
    };

    const auto dispatch_hover_move = [&state, &chain_of, target]() {
        if (target == kInvalidNode) return;
        for (const NodeId id : chain_of(target)) {
            Node& node = state.frame.node(id);
            if (node.on_hover_move) {
                auto handler = node.on_hover_move;
                handler(state.m_mouse_x - node.rect.x, state.m_mouse_y - node.rect.y);
            }
        }
    };
    if (target == state.m_hover_node) {
        // A rebuild recreates the nodes behind the same ids, so the cached
        // target can be a fresh node with its hover state cleared. Re-apply the
        // whole chain's blend without firing enter/leave callbacks.
        for (const NodeId id : chain_of(target)) {
            Node& node = state.frame.node(id);
            if (!node.hovered) {
                node.hovered = true;
                begin_hover_transition(state, node, 1.0f);
                state.m_needs_render = true;
            }
        }
        dispatch_hover_move();
        return;
    }

    const NodeId previous = state.m_hover_node;
    state.m_hover_node = target;
    bench::hover_event();
    if (std::getenv("BAMBOO_CLICK_TRACE")) {
        const Node* tn = (target != kInvalidNode && target < state.frame.node_count())
                             ? &state.frame.node(target)
                             : nullptr;
        std::fprintf(stderr,
                     "[hover] target %u -> %u at (%.1f,%.1f) kind=%d comp=%s key=%s "
                     "rect=(%.1f,%.1f,%.1f,%.1f) hovstyle=%d mix=%.2f\n",
                     previous, target, state.m_mouse_x, state.m_mouse_y,
                     tn ? int(tn->kind) : -1, tn ? tn->component.c_str() : "-",
                     tn ? tn->key.c_str() : "-", tn ? tn->rect.x : 0.0f,
                     tn ? tn->rect.y : 0.0f, tn ? tn->rect.w : 0.0f, tn ? tn->rect.h : 0.0f,
                     tn ? int(tn->has_hover_style) : 0, tn ? tn->hover_mix : 0.0f);
    }

    // Diff the ancestor chains: nodes only in the previous chain leave
    // (deepest first), nodes only in the new chain enter (shallowest first),
    // and the shared ancestors stay hovered untouched. Callbacks are copied
    // first because a handler may rebuild the frame.
    const std::vector<NodeId> prev_chain = chain_of(previous);
    const std::vector<NodeId> new_chain = chain_of(target);

    std::vector<std::function<void()>> leaves;
    for (const NodeId id : prev_chain) {
        if (in_chain(new_chain, id)) continue;
        Node& node = state.frame.node(id);
        node.hovered = false;
        begin_hover_transition(state, node, 0.0f);
        if (id == previous) state.m_hover_leave_node = previous;
        if (node.on_hover_leave) leaves.push_back(node.on_hover_leave);
    }

    std::vector<std::function<void()>> enters;
    for (auto it = new_chain.rbegin(); it != new_chain.rend(); ++it) {
        if (in_chain(prev_chain, *it)) continue;
        Node& node = state.frame.node(*it);
        node.hovered = true;
        begin_hover_transition(state, node, 1.0f);
        if (node.on_hover_enter) enters.push_back(node.on_hover_enter);
    }

    state.m_needs_render = true;
    for (auto& cb : leaves) cb();
    for (auto& cb : enters) cb();
    dispatch_hover_move();
}

void run_scheduled(AppState& state) {
    const double now = glfwGetTime();
    std::vector<std::function<void()>> due;
    for (auto it = state.m_scheduled.begin(); it != state.m_scheduled.end();) {
        if (it->deadline <= now) {
            due.push_back(std::move(it->callback));
            it = state.m_scheduled.erase(it);
        } else {
            ++it;
        }
    }
    for (auto& callback : due) {
        if (callback) callback();
    }
}

double next_scheduled_deadline(const AppState& state) {
    double next = std::numeric_limits<double>::infinity();
    for (const auto& timer : state.m_scheduled) {
        next = std::min(next, timer.deadline);
    }
    return next;
}

// A live gesture shifts the whole travelling set with a paint-only offset and
// raises it above the page, so picking a card up never reflows the layout it
// came from. The rebuild on release drops both: the nodes start neutral again.
void apply_drag_offsets(AppState& state) {
    const DragSession& drag = state.m_drag;
    if (!drag.active) return;

    for (NodeId id = 0; id < state.frame.node_count(); ++id) {
        Node& node = state.frame.node(id);
        if (!drag.travels(node)) continue;
        // Window-drag (custom titlebar) moves the OS window, not the node.
        if (node.drag_key == "window") continue;

        float ox = drag.dx();
        float oy = drag.dy();
        if (node.drag_axis != DragAxis::Free) {
            const bool horizontal = node.drag_axis == DragAxis::Horizontal;
            // The pill keeps the grabbed point under the cursor, measured
            // against the box it occupies *now*: a live reorder moves the
            // slot, so a raw delta would make it jump to the new position
            // instead of staying where the pointer is.
            ox = horizontal ? drag.x - drag.grab_x - node.rect.x : 0.0f;
            oy = horizontal ? 0.0f : drag.y - drag.grab_y - node.rect.y;
            for (NodeId at = node.parent; at != kInvalidNode;
                 at = state.frame.node(at).parent) {
                const Node& bounds = state.frame.node(at);
                if (!bounds.drag_bounds) continue;
                if (horizontal) {
                    const float min = bounds.rect.x - node.rect.x;
                    const float max = bounds.rect.x + bounds.rect.w - node.rect.w -
                                      node.rect.x;
                    ox = std::clamp(ox, min, std::max(min, max));
                } else {
                    const float min = bounds.rect.y - node.rect.y;
                    const float max = bounds.rect.y + bounds.rect.h - node.rect.h -
                                      node.rect.y;
                    oy = std::clamp(oy, min, std::max(min, max));
                }
                break;
            }
        }

        node.style.anim_offset_x = ox;
        node.style.anim_offset_y = oy;
        node.style.index = kDragLayer;
    }
}

// Hands the payload to the target and resets the gesture *before* the handler
// runs: the handler writes state, which rebuilds the tree, and a session that
// still pointed into that tree would be stale by the next event.
void finish_drag_drop(AppState& state) {
    DragSession& drag = state.m_drag;
    if (!drag.active) return;
    if (!drag.moved) {
        // A press that never travelled is a click; let the normal path see it.
        drag.reset();
        return;
    }
    // Resolve against the tree as it is *now*: a rebuild during the gesture
    // (state clips, live reorder) invalidates the id stored by the last move,
    // so replaying it could drop on another node or on nothing at all.
    const NodeId target_node = input::drop_target_at(
        state.frame, drag.x, drag.y, drag.item, drag.group);
    if (target_node == kInvalidNode ||
        target_node >= state.frame.node_count() ||
        !state.frame.node(target_node).on_drop) {
        drag.reset();
        return;
    }

    const Node& target = state.frame.node(target_node);
    DropEvent event;
    event.item = drag.item;
    event.group = drag.group;
    event.items = drag.items;
    event.target = target.key;
    event.x = drag.x;
    event.y = drag.y;
    event.dx = drag.dx();
    event.dy = drag.dy();
    event.side = (drag.x < target.rect.x + target.rect.w * 0.5f)
                     ? DropSide::Before
                     : DropSide::After;
    auto handler = target.on_drop;
    drag.reset();
    handler(event);
}

void rebuild_key_index(AppState& state) {
    state.m_key_index.clear();
    for (NodeId id = 0; id < NodeId(state.frame.node_count()); ++id) {
        const Node& node = state.frame.node(id);
        if (!node.key.empty()) state.m_key_index.emplace(node.key, id);
    }
}

bool paint_audit_enabled() {
    static const bool enabled = [] {
        const char* e = std::getenv("BAMBOO_PAINT_AUDIT");
        return e && std::atoi(e) != 0;
    }();
    return enabled;
}

void run_paint_update(AppState& state, bool mark_manual = true) {
    if (!state.m_paint_update) return;
    const bool audit = paint_audit_enabled();
    if (audit) state.m_paint_audit.capture(state.frame, state.frame.root(), state.m_generation);
    detail::set_frame(&state.frame);
    state.m_paint_update();
    if (audit) (void)state.m_paint_audit.check(state.frame, state.frame.root(), state.m_generation, true);
    if (mark_manual) state.frame.set_update_mode(UpdateMode::Manual);
}

std::chrono::steady_clock::time_point g_bench_frame_begin;
bench::Counters g_bench_counters_before;

void draw_frame(AppState& state, bool allow_partial = true,
                const render::Renderer::DamageHint* hint = nullptr) {
    apply_drag_offsets(state);
    if (const wgpu::TextureView view = state.m_gpu.begin_frame()) {
        static const bool frame_log = std::getenv("BAMBOO_FRAME_LOG") != nullptr;
        static double frame_log_last = 0.0;
        const double frame_log_now = glfwGetTime();
        if (frame_log) {
            static double cpu_last = 0.0;
            static auto cpu_begin = std::chrono::steady_clock::now();
            (void)cpu_begin;
            const double cpu_now = process_cpu_seconds();
            std::fprintf(stderr, "[frame] t=%.3f dt=%.2fms cpu=%.2fms nodes=%u gen=%u\n", frame_log_now,
                         frame_log_last > 0.0 ? (frame_log_now - frame_log_last) * 1000.0 : 0.0,
                         cpu_last > 0.0 ? (cpu_now - cpu_last) * 1000.0 : 0.0,
                         unsigned(state.frame.node_count()), state.frame.generation());
            cpu_last = cpu_now;
        }
        frame_log_last = frame_log_now;
        // Real-time FPS/phase logger (BAMBOO_FPS_LOG=1): every 120 presented
        // frames, print sustained fps and per-frame average phase times from
        // the bench counters. Zero cost when disabled (one branch).
        {
            static const bool fps_log = std::getenv("BAMBOO_FPS_LOG") != nullptr;
            if (fps_log) {
                static uint64_t frames = 0;
                static auto last = std::chrono::steady_clock::now();
                static double t_text = 0, t_paint = 0, t_blur = 0, t_present = 0;
                static double t_snap = 0, t_snapw = 0;
                static uint64_t t_calls = 0, t_draws = 0;
                ++frames;
                const double since_last =
                    std::chrono::duration<double>(std::chrono::steady_clock::now() - last)
                        .count();
                if (frames >= 60 || (frames >= 10 && since_last >= 3.0)) {
                    const auto now = std::chrono::steady_clock::now();
                    const double secs =
                        std::chrono::duration<double>(now - last).count();
                    const auto& c = bench::counters();
                    std::fprintf(
                        stderr,
                        "[fps] fps=%.1f ms=%.2f vp=%.0fx%.0f nodes=%u text=%.2fms paint=%.2fms blur=%.2fms present=%.2fms snap=%.2fms snapw=%.2fms draws=%.0f textcalls=%.0f\n",
                        secs > 0 ? frames / secs : 0.0, secs > 0 ? 1000.0 * secs / frames : 0.0,
                        state.frame.viewport().w, state.frame.viewport().h,
                        unsigned(state.frame.node_count()),
                        (c.text_ms - t_text) / frames, (c.paint_ms - t_paint) / frames,
                        (c.blur_ms - t_blur) / frames, (c.present_ms - t_present) / frames,
                        (c.snapshot_ms - t_snap) / frames,
                        (c.snapshot_walk_ms - t_snapw) / frames,
                        double(c.draw_calls - t_draws) / frames,
                        double(c.text_calls - t_calls) / frames);
                    t_text = c.text_ms;
                    t_paint = c.paint_ms;
                    t_blur = c.blur_ms;
                    t_present = c.present_ms;
                    t_snap = c.snapshot_ms;
                    t_snapw = c.snapshot_walk_ms;
                    t_calls = c.text_calls;
                    t_draws = c.draw_calls;
                    frames = 0;
                    last = now;
                }
            }
        }
        const bool timing_log = std::getenv("BAMBOO_FRAME_LOG") != nullptr;
        auto t0 = std::chrono::steady_clock::now();
        double c0 = 0.0, c1 = 0.0;
        if (timing_log) c0 = process_cpu_seconds();
        state.m_renderer.render(state.frame, Theme::current(), view,
                                state.m_gpu.current_texture(), state.m_scale,
                                glfwGetTime(), allow_partial, hint);
        auto t1 = std::chrono::steady_clock::now();
        if (timing_log) {
            c1 = process_cpu_seconds();
            std::fprintf(stderr, "[render] wall=%.2fms cpu=%.2fms\n",
                         std::chrono::duration<double, std::milli>(t1 - t0).count(),
                         (c1 - c0) * 1000.0);
        }
        state.m_gpu.end_frame();
        state.m_last_present_ms = state.m_gpu.last_present_ms();
    }
    if (bench::frame_log_enabled()) {
        const bench::Counters& after = bench::counters();
        const double total_ms =
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - g_bench_frame_begin)
                .count();
        bench::frame_event(total_ms, after.build_ms - g_bench_counters_before.build_ms,
                           after.layout_ms - g_bench_counters_before.layout_ms,
                           after.paint_ms - g_bench_counters_before.paint_ms,
                           after.present_ms - g_bench_counters_before.present_ms,
                           state.frame.node_count(),
                           after.draw_calls - g_bench_counters_before.draw_calls);
    }
}

retained::LayoutContext make_retained_context(const AppState& state) {
    retained::LayoutContext ctx;
    ctx.width = state.m_logical_w;
    ctx.height = state.m_logical_h;
    ctx.scale = state.m_scale;
    ctx.font_generation = txt::font_generation();
    ctx.theme_font_size = Theme::current().font_size;
    return ctx;
}

void merge_binding_update(bindings::Update& dst, bindings::Update&& src) {
    dst.changed = dst.changed || src.changed;
    dst.layout_changed = dst.layout_changed || src.layout_changed;
    dst.style_changed = dst.style_changed || src.style_changed;
    dst.full = dst.full || src.full;
    if (!src.damage.empty()) {
        dst.damage.insert(dst.damage.end(), src.damage.begin(), src.damage.end());
    }
}

// Applies queued Signal/State binding sources on the retained frame. Paint-only
// changes become an explicit damage hint for the renderer; layout-affecting
// changes run layout on the existing tree (no build), reapply bounds bindings
// and repaint the full frame.
void process_pending_bindings(AppState& state) {
    const bool all = state.m_pending_all_bindings;
    if (!all && state.m_pending_signals.empty() && state.m_pending_state_keys.empty()) {
        return;
    }
    if (state.m_scroll_active || state.m_autoscroll_active) {
        // Let the scroll glide finish; the pending sources stay queued.
        return;
    }
    if (state.frame.root() == kInvalidNode || state.frame.node_count() == 0) {
        state.m_pending_signals.clear();
        state.m_pending_state_keys.clear();
        state.m_pending_all_bindings = false;
        return;
    }
    if (state.m_dirty) {
        // A rebuild is already scheduled; the fresh build re-registers and
        // applies every binding against the latest sources.
        state.m_pending_signals.clear();
        state.m_pending_state_keys.clear();
        state.m_pending_all_bindings = false;
        return;
    }
    std::vector<const SignalBase*> signals = std::move(state.m_pending_signals);
    state.m_pending_signals.clear();
    std::vector<std::string> keys = std::move(state.m_pending_state_keys);
    state.m_pending_state_keys.clear();
    state.m_pending_all_bindings = false;

    static const bool update_trace = std::getenv("BAMBOO_UPDATE_TRACE") != nullptr;
    const auto trace_eval0 = std::chrono::steady_clock::now();
    bindings::Update total;
    if (all) {
        merge_binding_update(total, state.m_bindings.apply_all(state.frame, true, true));
    } else {
        // Deduplicate sources queued several times before this frame.
        std::vector<const SignalBase*> unique_signals;
        for (const SignalBase* s : signals) {
            if (std::find(unique_signals.begin(), unique_signals.end(), s) ==
                unique_signals.end()) {
                unique_signals.push_back(s);
            }
        }
        for (const SignalBase* s : unique_signals) {
            merge_binding_update(
                total, state.m_bindings.evaluate(state.frame, s, nullptr, true, true));
        }
        std::sort(keys.begin(), keys.end());
        keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
        for (const std::string& key : keys) {
            const std::string_view key_view = key;
            merge_binding_update(
                total, state.m_bindings.evaluate(state.frame, nullptr, &key_view, true, true));
        }
    }
    const auto trace_eval1 = std::chrono::steady_clock::now();
    if (!total.changed) return;
    if (total.style_changed) layout::resolve_inheritance(state.frame, state.frame.root());
    const auto trace_res1 = std::chrono::steady_clock::now();
    if (update_trace) {
        const auto ms = [](auto x, auto y) {
            return std::chrono::duration<double, std::milli>(y - x).count();
        };
        std::fprintf(stderr, "[update] bindings=%.3fms resolve=%.3fms damage=%zu layout=%d\n",
                     ms(trace_eval0, trace_eval1), ms(trace_eval1, trace_res1),
                     total.damage.size(), total.layout_changed ? 1 : 0);
    }
    if (total.layout_changed) {
        state.frame.set_update_mode(UpdateMode::Global);
        layout::compute(state.frame, state.frame.root(), state.m_logical_w,
                        state.m_logical_h, state.m_scale);
        if (!state.m_bindings.empty()) state.m_bindings.apply_all(state.frame, true, false);
        state.m_retained.finalize(state.frame, state.frame.root(),
                                  make_retained_context(state));
        state.m_binding_layout_repaint = true;
        state.m_has_explicit_damage = true;
        state.m_explicit_damage_full = true;
        state.m_explicit_damage.clear();
        state.m_needs_render = true;
    } else if (!total.damage.empty() || total.full) {
        state.frame.set_update_mode(UpdateMode::PaintBindings);
        state.m_explicit_damage = std::move(total.damage);
        state.m_explicit_damage_full = total.full;
        state.m_has_explicit_damage = true;
        state.m_needs_render = true;
    }
}

double refresh_interval_for(GLFWwindow* window, bool wayland) {
    if (!window) return 1.0 / 60.0;
    if (wayland) {
        GLFWmonitor* monitor = nullptr;
#if defined(BAMBOO_GLFW_WAYLAND_SHELL)
        monitor = bamboo_glfw_wayland_monitor(window);
#endif
        if (!monitor) monitor = glfwGetPrimaryMonitor();
        const GLFWvidmode* mode = monitor ? glfwGetVideoMode(monitor) : nullptr;
        return mode && mode->refreshRate > 0 ? 1.0 / double(mode->refreshRate)
                                             : 1.0 / 60.0;
    }
    int wx = 0, wy = 0, ww = 0, wh = 0;
    glfwGetWindowPos(window, &wx, &wy);
    glfwGetWindowSize(window, &ww, &wh);
    const int cx = wx + ww / 2;
    const int cy = wy + wh / 2;
    int count = 0;
    GLFWmonitor** monitors = glfwGetMonitors(&count);
    GLFWmonitor* chosen = nullptr;
    for (int i = 0; i < count; ++i) {
        int mx = 0, my = 0;
        glfwGetMonitorPos(monitors[i], &mx, &my);
        const GLFWvidmode* mode = glfwGetVideoMode(monitors[i]);
        if (!mode) continue;
        if (cx >= mx && cx < mx + mode->width && cy >= my && cy < my + mode->height) {
            chosen = monitors[i];
            break;
        }
    }
    if (!chosen) chosen = glfwGetPrimaryMonitor();
    const GLFWvidmode* mode = chosen ? glfwGetVideoMode(chosen) : nullptr;
    if (mode && mode->refreshRate > 0) return 1.0 / double(mode->refreshRate);
    return 1.0 / 60.0;
}

void refresh_metrics(AppState& state, bool configure_gpu = true) {
    if (state.m_window) {
        state.m_refresh_interval =
            refresh_interval_for(state.m_window, state.m_wayland);
    }
    int ww = 0, wh = 0, fw = 0, fh = 0;
    glfwGetWindowSize(state.m_window, &ww, &wh);
    glfwGetFramebufferSize(state.m_window, &fw, &fh);
    float sx = 1.0f;
    glfwGetWindowContentScale(state.m_window, &sx, nullptr);

    // The atlas must rasterize at the surface's true pixel density.
    const detail::WindowMetrics metrics = detail::window_metrics(ww, wh, fw, fh, sx);
    state.m_logical_w = metrics.width;
    state.m_logical_h = metrics.height;
    state.m_scale = metrics.scale;
    // A minimized Cocoa window can report a zero framebuffer. Keep the last
    // valid drawable configuration and retry when the restore callback reports
    // a positive physical size.
    if (fw > 0 && fh > 0 && (fw != state.m_fb_w || fh != state.m_fb_h)) {
        state.m_fb_w = fw;
        state.m_fb_h = fh;
        if (configure_gpu) {
            state.m_gpu.configure(fw, fh, state.m_scale);
            state.m_resize = false;
        }
    }
}

// Everything the host holds that points into reloadable code: node callbacks,
    // timers the old view scheduled, focused and hovered ids. Dropping it before
    // a swap is what makes unmapping the previous module safe.
    void detach_module_state(AppState& state) {
        state.m_scheduled.clear();
        state.m_paint_update = nullptr;
        state.m_key_index.clear();
        state.m_bindings.reset();
        state.m_retained.reset();
        state.m_paint_audit.reset();
        state.m_pending_signals.clear();
        state.m_pending_state_keys.clear();
        state.m_pending_all_bindings = false;
        state.m_has_explicit_damage = false;
        state.m_explicit_damage.clear();
        state.m_binding_layout_repaint = false;
        state.state().end_read_tracking();
        state.frame.reset();
        state.m_edits.clear();
        state.m_focused_edit.clear();
        state.m_focused_node = kInvalidNode;
        state.m_hover_node = kInvalidNode;
        state.m_drag_node = kInvalidNode;
        state.m_drag_node_key.clear();
        state.m_scrollbar_hover_node = kInvalidNode;
        state.m_scrollbar_x_hover_node = kInvalidNode;
        state.m_scroll_container_hover_node = kInvalidNode;
        state.m_scroll_drag_node = kInvalidNode;
        state.m_scroll_drag_key.clear();
        state.m_scroll_drag_horizontal = false;
        state.m_drag.reset();

        state.m_pressed = false;
        state.m_selection_dragged = false;
        state.m_overlay = AppState::OverlayState{};
        state.m_splitter_drag = AppState::SplitterDrag{};
    }

// The app module owns the window and the theme it asks for. Both are re-read
// after a swap, so editing the title, the size or a token in the app's own
// source is applied to the window that is already open.
void apply_module_appearance(AppState& state) {
    if (const Theme* theme = state.m_hot->theme()) Theme::set(*theme);
    const WindowOptions* options = state.m_hot->window();
    if (!options) return;

    if (!options->title.empty() && options->title != state.m_applied_window.title) {
        glfwSetWindowTitle(state.m_window, options->title.c_str());
        state.m_applied_window.title = options->title;
    }
    const WindowSizeLimits limits = options->size_limits.normalized();
    if (!(limits == state.m_applied_window.size_limits)) {
        state.set_window_size_limits(limits);
        state.m_applied_window.size_limits = limits;
    }
    if (options->width > 0 && options->height > 0) {
        const WindowSize target =
            clamp_window_size(options->width, options->height,
                              state.m_window_size_limits);
        if (target.width != state.m_applied_window.width ||
            target.height != state.m_applied_window.height) {
            glfwSetWindowSize(state.m_window, target.width, target.height);
            state.m_applied_window.width = target.width;
            state.m_applied_window.height = target.height;
            state.m_resize = true;
            state.m_dirty = true;
        }
    }
}

} // namespace

int App::run(const WindowOptions& options, std::function<Element(Ui&)> build) {
    return run(options, Theme::current(), std::move(build));
}

namespace {

desktop::AppIdentity resolve_app_identity(const WindowOptions& options) {
    if (!options.app.app_id.empty()) return options.app;
    if (const desktop::AppIdentity* embedded = desktop::embedded_app_identity()) {
        if (embedded->valid()) return *embedded;
    }
    return {};
}

desktop::WindowHandle make_window_handle(GLFWwindow* window,
                                         const gpu::Context::NativeSurface& native,
                                         bool native_ok) {
    desktop::WindowHandle handle;
    handle.glfw_window = window;
#if defined(__linux__)
    if (native_ok) {
        handle.wayland = native.wayland;
        if (native.wayland) {
            handle.wayland_display = native.display;
            handle.wayland_surface = native.handle;
        } else {
            handle.x11_display = native.display;
            handle.x11_window = native.x11_window;
        }
    }
#elif defined(_WIN32)
    handle.win32_hwnd = native_ok ? native.handle : glfwGetWin32Window(window);
#elif defined(__APPLE__)
    handle.cocoa_window = window;
#else
    (void)native;
    (void)native_ok;
#endif
    return handle;
}

} // namespace

namespace {

bool init_glfw([[maybe_unused]] const WindowOptions& options) {
#if defined(__linux__) && defined(GLFW_PLATFORM_WAYLAND) // GLFW 3.4
    // GLFW follows the session type by default. BAMBOO_WINDOW_BACKEND forces one
    // backend, e.g. x11 for an app that embeds X11 windows.
    const char* requested = std::getenv("BAMBOO_WINDOW_BACKEND");
    const std::string_view backend = requested ? requested : "";
    const bool forced = backend == "x11" || backend == "wayland";
    if (forced) {
        glfwInitHint(GLFW_PLATFORM,
                     backend == "x11" ? GLFW_PLATFORM_X11 : GLFW_PLATFORM_WAYLAND);
    } else if (!backend.empty() && backend != "auto") {
        BAMBOO_WARN("BAMBOO_WINDOW_BACKEND=%s is not auto, wayland or x11; using auto",
                    requested);
    }
    // libdecor only draws the native titlebar where the compositor does not.
    // A frameless window skips it and the GTK plugin it loads.
    glfwInitHint(GLFW_WAYLAND_LIBDECOR, options.native_titlebar
                                            ? GLFW_WAYLAND_PREFER_LIBDECOR
                                            : GLFW_WAYLAND_DISABLE_LIBDECOR);
    if (glfwInit()) return true;
    // In a Wayland session GLFW does not try X11 when the connection fails.
    if (forced || !std::getenv("DISPLAY")) return false;
    BAMBOO_WARN("GLFW: no native backend for this session, trying X11");
    glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_X11);
#endif
    return glfwInit() == GLFW_TRUE;
}

} // namespace

int App::run(const WindowOptions& options, const Theme& theme,
             std::function<Element(Ui&)> build) {
    const auto startup_begin = std::chrono::steady_clock::now();
    const auto elapsed_ms = [](std::chrono::steady_clock::time_point from) {
        return std::chrono::duration<double, std::milli>(
                   std::chrono::steady_clock::now() - from)
            .count();
    };
    const auto since_process_start = [] {
        return std::chrono::duration<double, std::milli>(
                   std::chrono::steady_clock::now() - g_process_start)
            .count();
    };
    const auto startup_ms = [&] { return elapsed_ms(startup_begin); };

    AppState state;
    state.m_startup.marks.entry = std::chrono::duration<double, std::milli>(
                                      startup_begin - g_process_start)
                                      .count();
    state.m_window_size_limits = options.size_limits.normalized();
    const WindowSize initial_size =
        clamp_window_size(options.width, options.height, state.m_window_size_limits);
    // On macOS, Dawn device creation is the only background phase: Cocoa,
    // CAMetalLayer, the Dawn surface, renderer and every frame operation stay
    // serialized on the GLFW/UI thread, so the window cannot race surface
    // lifetime. On Linux and Windows, device, surface and renderer keep
    // initializing on the background worker, overlapping GLFW/window setup and
    // the first-frame build for fast startup.
    gpu::Context::NativeSurface native{};
    bool native_ok = false;
    bool gpu_init_ready = false;
#if !defined(__APPLE__)
    std::binary_semaphore gpu_native_ready{0};
    std::jthread gpu_worker([&] {
        state.m_startup.marks.worker_start = since_process_start();
        const auto device_begin = std::chrono::steady_clock::now();
        bool ok = state.m_gpu.init_device(options.vsync);
        state.m_startup.gpu_device = elapsed_ms(device_begin);
        // Start compiling the rect/text pipelines as soon as the device exists,
        // before waiting for the native window/surface. The swapchain format
        // is almost always BGRA8Unorm (and create_surface prefers it); if the
        // real surface format differs we re-init with the actual format below.
        const auto renderer_begin = std::chrono::steady_clock::now();
        if (ok) {
            ok = state.m_renderer.init(state.m_gpu.device, state.m_gpu.queue,
                                       wgpu::TextureFormat::BGRA8Unorm,
                                       state.m_gpu.instance);
        }
        state.m_startup.renderer = elapsed_ms(renderer_begin);
        gpu_native_ready.acquire();
        const auto surface_begin = std::chrono::steady_clock::now();
        if (ok && native_ok) ok = state.m_gpu.create_surface(native);
        state.m_startup.surface = elapsed_ms(surface_begin);
        if (ok && state.m_gpu.format != wgpu::TextureFormat::BGRA8Unorm) {
            const auto reinit_begin = std::chrono::steady_clock::now();
            ok = state.m_renderer.init(state.m_gpu.device, state.m_gpu.queue,
                                       state.m_gpu.format, state.m_gpu.instance);
            state.m_startup.renderer += elapsed_ms(reinit_begin);
        }
        gpu_init_ready = ok;
    });
#endif

    glfwSetErrorCallback([](int code, const char* description) {
        BAMBOO_ERROR("GLFW %d: %s", code, description);
    });

    if (!init_glfw(options)) {
        BAMBOO_ERROR("GLFW: init failed");
#if defined(__APPLE__)
        state.m_gpu.shutdown();
#else
        gpu_native_ready.release();
#endif
        return 1;
    }
    state.m_startup.marks.glfw_init = since_process_start();
    glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
    glfwWindowHint(GLFW_SCALE_TO_MONITOR, GLFW_TRUE);
    glfwWindowHint(GLFW_RESIZABLE, GLFW_TRUE);
    glfwWindowHint(GLFW_DECORATED, options.native_titlebar ? GLFW_TRUE : GLFW_FALSE);
    // Build, lay out and present the first frame before the window is mapped.
    // Otherwise the compositor can briefly show an empty/transparent surface.
    glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
#if defined(_WIN32)
    // Activation is deferred until the real first content is visible (after
    // DWM cloak removal), never while the window is being initialized.
    glfwWindowHint(GLFW_FOCUS_ON_SHOW, GLFW_FALSE);
#endif

    // Identity hints must be set before the native window is created: GLFW
    // copies them into XClassHint (WM_CLASS) and xdg_toplevel.set_app_id.
    state.m_identity = resolve_app_identity(options);
    if (state.m_identity.valid()) {
        desktop::prepare_process_identity(state.m_identity);
        const desktop::WindowIdentityHints hints =
            desktop::window_identity_hints(state.m_identity);
#ifdef GLFW_X11_CLASS_NAME
        if (!hints.x11_class_name.empty()) {
            glfwWindowHintString(GLFW_X11_CLASS_NAME, hints.x11_class_name.c_str());
        }
        if (!hints.x11_instance_name.empty()) {
            glfwWindowHintString(GLFW_X11_INSTANCE_NAME, hints.x11_instance_name.c_str());
        }
#endif
#ifdef GLFW_WAYLAND_APP_ID
        if (!hints.wayland_app_id.empty()) {
            glfwWindowHintString(GLFW_WAYLAND_APP_ID, hints.wayland_app_id.c_str());
        }
#endif
    }

    GLFWwindow* window = glfwCreateWindow(initial_size.width, initial_size.height,
                                          options.title.c_str(), nullptr, nullptr);
    if (!window) {
        BAMBOO_ERROR("GLFW: cannot create window");
#if defined(__APPLE__)
        state.m_gpu.shutdown();
#else
        gpu_native_ready.release();
#endif
        glfwTerminate();
        return 1;
    }
    state.m_window = window;
    state.m_startup.marks.window_created = since_process_start();
    state.m_native_titlebar = options.native_titlebar;
    // Apply the same constraints the frameless/manual resize clamp uses.
    apply_window_size_limits(window, state.m_window_size_limits);

#if defined(__APPLE__)
    {
        std::jthread gpu_worker([&] {
            const auto device_begin = std::chrono::steady_clock::now();
            gpu_init_ready = state.m_gpu.init_device(options.vsync);
            state.m_startup.gpu_device = elapsed_ms(device_begin);
        });
        gpu_worker.join();
    }
    native_ok = state.m_gpu.capture_native(window, native);
    if (!gpu_init_ready || !native_ok) {
        BAMBOO_ERROR("WebGPU: device or native surface initialization failed");
        if (native_ok) state.m_gpu.release_native(native);
        state.m_gpu.shutdown();
        glfwDestroyWindow(window);
        glfwTerminate();
        return 1;
    }
    {
        const auto surface_begin = std::chrono::steady_clock::now();
        const bool surface_ok = state.m_gpu.create_surface(native);
        state.m_startup.surface = elapsed_ms(surface_begin);
        const auto renderer_begin = std::chrono::steady_clock::now();
        const bool renderer_ok = surface_ok &&
            state.m_renderer.init(state.m_gpu.device, state.m_gpu.queue,
                                  state.m_gpu.format, state.m_gpu.instance);
        state.m_startup.renderer = elapsed_ms(renderer_begin);
        gpu_init_ready = surface_ok && renderer_ok;
    }
    if (!gpu_init_ready) {
        BAMBOO_ERROR("WebGPU: context/renderer init failed");
        state.m_gpu.shutdown();
        glfwDestroyWindow(window);
        glfwTerminate();
        return 1;
    }
#else
#ifdef GLFW_PLATFORM_WAYLAND
    // A Wayland surface must have its role before the first buffer is attached,
    // and it only learns its scale once it has one. Nothing appears on screen
    // until that first frame is presented, so this never shows an empty window.
    if (glfwGetPlatform() == GLFW_PLATFORM_WAYLAND) glfwShowWindow(window);
#endif
    native_ok = state.m_gpu.capture_native(window, native);
#endif
    state.m_wayland = native.wayland;
    if (!native.wayland) {
        state.m_x11_window = native.x11_window;
        state.m_x11_display = native.display;
    }
    state.m_window_handle = make_window_handle(window, native, native_ok);
#if defined(_WIN32)
    // DWM cloaking: show the window without activating while it is cloaked,
    // keep it cloaked until real content (CPU first frame or GPU present+flush)
    // is ready, then uncloak and activate. This avoids the white flash and
    // keeps first-frame work away from activation/IME/TSF startup hooks.
    if (HWND hwnd = glfwGetWin32Window(window)) {
#ifndef DWMWA_CLOAK
#define DWMWA_CLOAK 13
#endif
        BOOL cloak = TRUE;
        if (SUCCEEDED(::DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak)))) {
            state.m_win32_cloaked = true;
            const auto show_begin = std::chrono::steady_clock::now();
            state.m_startup.marks.show_begin = since_process_start();
            glfwShowWindow(window); // SW_SHOWNA (focusOnShow=false), still cloaked
            state.m_startup.show = elapsed_ms(show_begin);
            state.m_startup.marks.show_end = since_process_start();
            state.m_win32_window_shown = true;
        } else {
            BAMBOO_WARN("win32: DwmSetWindowAttribute(DWMWA_CLOAK) failed; showing after first frame");
        }
    }
#endif
#if defined(_WIN32)
    auto reveal_win32_window = [&]() {
        if (!state.m_win32_cloaked) return;
        HWND hwnd = glfwGetWin32Window(window);
        if (!hwnd) return;
        BOOL cloak = FALSE;
        ::DwmSetWindowAttribute(hwnd, DWMWA_CLOAK, &cloak, sizeof(cloak));
        state.m_win32_cloaked = false;
        glfwFocusWindow(window);
        warm_win32_keyboard_layout(hwnd);
    };
#endif
    if (state.m_identity.valid()) {
        const desktop::BackendResult identity_result =
            desktop::apply_window_identity(state.m_identity, state.m_window_handle);
        if (!identity_result.backend.empty()) {
            state.m_desktop_backend = identity_result.backend;
        }
        if (!identity_result.ok && identity_result.supported) {
            BAMBOO_WARN("desktop identity (%s): %s", state.m_desktop_backend.c_str(),
                        identity_result.detail.c_str());
        }
        if (!state.m_identity.icon.bitmaps.empty()) {
#if !defined(__APPLE__)
            // GLFW's native window icon path (X11 _NET_WM_ICON / Win32
            // WM_SETICON); never call it on Wayland or macOS where it is
            // unsupported and reports GLFW_FEATURE_UNAVAILABLE.
            if (!state.m_window_handle.wayland) {
                std::vector<GLFWimage> images;
                for (const auto& bitmap : state.m_identity.icon.bitmaps) {
                    if (!bitmap.valid()) continue;
                    GLFWimage image{};
                    image.width = bitmap.width;
                    image.height = bitmap.height;
                    image.pixels = const_cast<unsigned char*>(bitmap.rgba.data());
                    images.push_back(image);
                }
                if (!images.empty()) {
                    glfwSetWindowIcon(window, int(images.size()), images.data());
                }
            }
#endif
            const desktop::BackendResult icon_result =
                desktop::apply_window_icon(state.m_identity.icon, state.m_window_handle);
            if (icon_result.ok) {
                state.m_current_icon = state.m_identity.icon;
            } else if (icon_result.supported) {
                BAMBOO_WARN("window icon (%s): %s", icon_result.backend.c_str(),
                            icon_result.detail.c_str());
            }
        }
        if (state.m_identity.install_user_desktop) {
            const desktop::DesktopInstallResult install =
                desktop::install_desktop_integration(state.m_identity);
            if (!install.ok) {
                BAMBOO_WARN("desktop integration: %s", install.message.c_str());
            } else if (install.skipped) {
                BAMBOO_INFO("desktop integration: %s", install.message.c_str());
            }
        }
    }
#if !defined(__APPLE__)
    gpu_native_ready.release();
#endif

    // Keep the window hidden until the first frame is built, laid out and
    // presented (glfwShowWindow at the end of the first frame) so the user
    // never sees an empty/theme-colored surface while startup work runs.
    // Standard cursors are now created on first use (see standard_cursor):
    // at startup the window is hidden and the cursor is the default one.
    state.m_startup.glfw = elapsed_ms(startup_begin);
    state.m_build = std::move(build);

    // The app decides its look; the module may change it on any reload.
    Theme::set(theme);
    state.m_applied_window.title = options.title;
    state.m_applied_window.width = initial_size.width;
    state.m_applied_window.height = initial_size.height;
    state.m_applied_window.size_limits = state.m_window_size_limits;

    // Hot reload is a property of the build, not of the app. cmake/BambooHot.cmake
    // emits the module description into the app target, and this weak lookup is
    // the only thing the core does to opt in: a plain build resolves to nullptr
    // and runs exactly as before.
    if (const hot::Config* hot_config = hot::config(); hot_config && hot_config->enabled) {
        state.m_hot = std::make_unique<hot::Supervisor>(
            *hot_config, hot::Supervisor::Hooks{[&state] { detach_module_state(state); },
                                                [&state] { state.m_dirty = true; }});
    }
    state.state().on_change([&state] { state.m_dirty = true; });
    state.state().on_key_change(
        [&state](std::string_view key) { state.queue_state_key(key); });

    glfwSetWindowUserPointer(window, &state);

    // IME configuration is data-driven: BAMBOO_IME_CONFIG (JSON) + BAMBOO_IME*
    // environment overrides; defaults live in bamboo::ime::defaults.
    {
        ime::ImeConfig ime_config;
        std::string ime_cfg_error;
        if (!ime::ImeConfig::load_from_env(ime_config, &ime_cfg_error)) {
            BAMBOO_WARN("ime: config error (%s); using defaults",
                        ime_cfg_error.c_str());
            ime_config = ime::ImeConfig::defaults();
        }
        state.m_ime.configure(ime_config);
    }

    const auto text_begin = std::chrono::steady_clock::now();
    if (!txt::init()) {
        BAMBOO_WARN("Text stack has no default font; text nodes will be empty");
    }
    if (!options.font_path.empty()) {
        txt::set_default_font(options.font_path);
    }
    // The GPU surface/renderer may still be initializing on the worker; this
    // pass only records initial logical metrics.
    refresh_metrics(state, false);
    state.m_startup.text = elapsed_ms(text_begin);
    state.m_startup.marks.text = since_process_start();

    detail::set_frame(&state.frame);
    detail::set_drag_session(&state.m_drag);
    SignalHook::install([&state] { state.m_dirty = true; });
    SignalHook::install_source(
        [&state](const SignalBase* source) { state.queue_signal(source); });

    // Discovered folders: manifests + entry points, generated by CMake.
    const auto components_begin = std::chrono::steady_clock::now();
    load_components(state.m_components);
    // Manifests stay data: editing one re-reads it without a rebuild. The
    // first poll only records the baseline (the embedded copies came from the
    // same files), so startup is quiet.
    state.m_manifests.attach(state.m_components);
    // The clips are embedded, so this reads no files unless a checkout has an
    // animations/ folder to override them.
    state.anim().attach(state.m_components);
    state.anim().set_live(true);
    state.m_startup.components = elapsed_ms(components_begin);
    state.m_startup.marks.components = since_process_start();

    glfwSetFramebufferSizeCallback(window, [](GLFWwindow* w, int, int) {
        auto* st = state_of(w);
        st->m_resize = true;
        st->m_dirty = true;
    });
    glfwSetWindowContentScaleCallback(window, [](GLFWwindow* w, float, float) {
        auto* st = state_of(w);
        st->m_resize = true;
        st->m_dirty = true;
    });
    glfwSetCursorEnterCallback(window, [](GLFWwindow* w, int entered) {
        auto* st = state_of(w);
        st->m_pointer_inside = entered == GLFW_TRUE;
        st->frame.set_pointer(st->m_mouse_x, st->m_mouse_y, st->m_pointer_inside);
        if (std::getenv("BAMBOO_CLICK_TRACE")) {
            std::fprintf(stderr, "[click] pointer entered=%d pos=(%.1f,%.1f)\n",
                         int(entered), st->m_mouse_x, st->m_mouse_y);
        }
        if (st->m_pointer_inside) {
            // Entering the window sends the position, not a motion event: the
            // cached point still belongs to wherever the cursor came from.
            double x = 0.0, y = 0.0;
            glfwGetCursorPos(w, &x, &y);
            st->m_mouse_x = float(x);
            st->m_mouse_y = float(y);
        }
        update_hover(*st);
        update_cursor(*st);
        st->m_needs_render = true;
        if (devtools::detail::picking()) st->m_dirty = true;
    });
    glfwSetCursorPosCallback(window, [](GLFWwindow* w, double x, double y) {
        auto* st = state_of(w);
        bench::input_event(0);
        st->m_mouse_x = float(x);
        st->m_mouse_y = float(y);
        // Position events only fire while the pointer is inside: restore the
        // flag here so a missed enter event cannot wedge hover or cursor state.
        st->m_pointer_inside = true;
        st->frame.set_pointer(float(x), float(y), true);
        // Effects that light towards the pointer (liquid glass cursor_light)
        // repaint on motion; nothing else pays for it.
        if (st->m_renderer.has_pointer_effects()) st->m_needs_render = true;
        if (st->m_window_resizing) {
            if (!st->m_window_resize_wm_active) {
                int wx = 0, wy = 0;
                glfwGetWindowPos(w, &wx, &wy);
                int new_x = 0, new_y = 0, new_w = 0, new_h = 0;
                st->window_resize_target((double)wx + x, (double)wy + y, new_x, new_y,
                                         new_w, new_h);
                glfwSetWindowPos(w, new_x, new_y);
                glfwSetWindowSize(w, new_w, new_h);
            }
            update_cursor(*st);
            st->m_needs_render = true;
            return;
        }
        // Every move can change the element the picker outlines, and that
        // highlight is part of the built tree.
        if (devtools::detail::picking()) st->m_dirty = true;

        if (st->m_drag.active) {
            // The payload is strings and the target is resolved against the
            // current tree, so a rebuild in the middle of the gesture is fine.
            const std::string previous_target = st->m_drag.target;
            const auto previous_side = st->m_drag.side;
            st->m_drag.update(st->frame, st->m_mouse_x, st->m_mouse_y);
            if (previous_target != st->m_drag.target ||
                previous_side != st->m_drag.side) {
                // A different target changes the hovered view, and a different
                // side changes where the drop lands even inside the same target:
                // live-reorder widgets need both to react while moving.
                st->m_dirty = true;
            }
            st->m_needs_render = true;
            // Paint-only movement: no rebuild, no reflow while the finger moves.
            return;
        }

        if (st->m_scroll_drag_node != kInvalidNode) {
            // A virtualized scrollbar drag can rebuild the frame mid-gesture:
            // re-resolve the viewport by its stable scroll key when node ids
            // shift between generations.
            if (!st->m_scroll_drag_key.empty() &&
                (st->m_scroll_drag_node >= st->frame.node_count() ||
                 st->frame.node(st->m_scroll_drag_node).scroll_key != st->m_scroll_drag_key)) {
                st->m_scroll_drag_node = kInvalidNode;
                for (NodeId i = 0; i < st->frame.node_count(); ++i) {
                    if (st->frame.node(i).scroll_key == st->m_scroll_drag_key) {
                        st->m_scroll_drag_node = i;
                        break;
                    }
                }
                if (st->m_scroll_drag_node == kInvalidNode) return;
            }
            if (st->m_scroll_drag_node >= st->frame.node_count()) return;
            Node& node = st->frame.node(st->m_scroll_drag_node);
            if (st->m_scroll_drag_horizontal) {
                const float travel = std::max(
                    1.0f, node.scrollbar_x_track.w - node.scrollbar_x_thumb.w);
                const float next = std::clamp(
                    st->m_scroll_drag_offset_x +
                        (st->m_mouse_x - st->m_scroll_drag_x) / travel * node.scroll_max_x,
                    0.0f, node.scroll_max_x);
                if (next != node.scroll_offset_x) {
                    // Dragging the thumb is direct (no easing) and shifts the
                    // existing rects instead of rebuilding the whole app.
                    layout::set_scroll_offset(st->frame, st->m_scroll_drag_node,
                                              node.scroll_offset, next);
                    node.scroll_target_x = next;
                    node.scroll_animating_x = false;
                    st->m_scroll_offsets_x[node.scroll_key] = next;
                    st->m_scroll_targets_x[node.scroll_key] = next;
                    st->m_needs_render = true;
                }
            } else {
                const float travel =
                    std::max(1.0f, node.scrollbar_track.h - node.scrollbar_thumb.h);
                const float next = std::clamp(
                    st->m_scroll_drag_offset +
                        (st->m_mouse_y - st->m_scroll_drag_y) / travel * node.scroll_max,
                    0.0f, node.scroll_max);
                if (next != node.scroll_offset) {
                    layout::set_scroll_offset(st->frame, st->m_scroll_drag_node, next,
                                              node.scroll_offset_x);
                    node.scroll_target = next;
                    node.scroll_animating = false;
                    st->m_scroll_offsets[node.scroll_key] = next;
                    st->m_scroll_targets[node.scroll_key] = next;
                    st->m_needs_render = true;
                    // Virtualized viewports only build a window of rows around
                    // the offset they were built at. A thumb drag moves the
                    // offset directly (no wheel/smooth step), so rebuild once
                    // it leaves that window or the viewport turns blank.
                    if (node.virtualized && node.virtual_row_height > 0.0f &&
                        !node.scroll_key.empty()) {
                        const float span = node.virtual_row_height *
                            (node.virtual_overscan_rows > 0.0f
                                 ? node.virtual_overscan_rows : 12.0f);
                        const float& built = st->m_virtual_built[node.scroll_key];
                        if (std::abs(next - built) > span) {
                            st->m_dirty = true;
                            st->m_scroll_window_changed = true;
                        }
                    }
                }
            }
            update_hover(*st);
            update_cursor(*st);
            return;
        }

        if (st->m_pressed && st->m_splitter_node != kInvalidNode) {
            // The cursor is already the resize cursor and the layout is being
            // edited in place, so skip hover hit-testing during the gesture.
            update_splitter_drag(*st);
            return;
        }

        if (st->m_pressed && st->m_resize_target_node != kInvalidNode) {
            const NodeId target = st->m_resize_target_node;
            if (target < st->frame.node_count()) {
                Node& node = st->frame.node(target);
                if (node.resizable) {
                    float new_w = std::clamp(
                        st->m_resize_start_w + (st->m_mouse_x - st->m_resize_start_x),
                        node.resize_min_w, 4096.0f);
                    float new_h = std::clamp(
                        st->m_resize_start_h + (st->m_mouse_y - st->m_resize_start_y),
                        node.resize_min_h, 4096.0f);
                    clamp_resize_to_parent(st->frame, target, new_w, new_h);
                    const std::string key = resize_key(st->frame, target);
                    const auto [it, inserted] = st->m_resizes.try_emplace(
                        key, AppState::ResizeState{new_w, new_h});
                    if (inserted || std::fabs(it->second.width - new_w) > 0.01f ||
                        std::fabs(it->second.height - new_h) > 0.01f) {
                        it->second = AppState::ResizeState{new_w, new_h};
                        node.style.width = px(new_w);
                        node.style.height = px(new_h);
                        st->m_reflow = true;
                    }
                }
            }
            return;
        }

        if (st->m_pressed && st->m_pointer_surface != kInvalidNode &&
            st->m_pointer_surface < st->frame.node_count()) {
            Node& node = st->frame.node(st->m_pointer_surface);
            if (node.on_pointer_move) {
                auto handler = node.on_pointer_move;
                handler(st->m_mouse_x - node.rect.x, st->m_mouse_y - node.rect.y);
            }
        }
        if (st->m_pressed && st->m_drag_node != kInvalidNode) {
            input::dispatch_drag(st->frame, st->m_drag_node, st->m_mouse_x, st->m_mouse_y);
        } else if (st->m_pressed) {
            TextSelection& selection = st->frame.selection();
            if (selection.anchor_node != kInvalidNode &&
                selection.anchor_node < st->frame.node_count()) {
                if (!selection.active &&
                    (std::fabs(st->m_mouse_x - st->m_press_x) > 2.0f ||
                     std::fabs(st->m_mouse_y - st->m_press_y) > 2.0f)) {
                    selection.active = true;
                    st->m_selection_dragged = true;
                }

                // Snap the moving endpoint to a real character instead of
                // following the mouse as a free-floating pixel line. The
                // focus may cross into other selectable text nodes
                // (multi-node selection); over non-text it stays put.
                if (const NodeId hit = input::text_at(st->frame, st->m_mouse_x,
                                                      st->m_mouse_y);
                    hit != kInvalidNode) {
                    selection.focus_node = hit;
                    selection.focus =
                        caret_from_point(st->frame, hit, st->m_mouse_x, st->m_mouse_y);
                } else if (selection.focus_node == selection.anchor_node) {
                    selection.focus = caret_from_point(st->frame, selection.anchor_node,
                                                       st->m_mouse_x, st->m_mouse_y);
                }
                if (selection.focus_node == st->m_focused_node) {
                    if (auto it = st->m_edits.find(st->m_focused_edit);
                        it != st->m_edits.end()) {
                        it->second.caret = selection.focus;
                        it->second.anchor = selection.anchor;
                        st->frame.node(selection.focus_node).caret = selection.focus;
                        st->m_ime_context_dirty = true;
                    }
                }
                st->m_needs_render = true;
            }
        }
        update_hover(*st);
        update_cursor(*st);
    });
    glfwSetMouseButtonCallback(window, [](GLFWwindow* w, int button, int action, int mods) {
        auto* st = state_of(w);
        bench::input_event(1);
        auto& selection = st->frame.selection();

        // Opt-in click forensics (BAMBOO_CLICK_TRACE=1): every press/release
        // with the latch state that decides where the event goes, plus the
        // branch taken below. This is how a "clicks just died" report gets
        // pinned to the exact gate that swallowed the event.
        static const bool click_trace = std::getenv("BAMBOO_CLICK_TRACE") != nullptr;
        if (click_trace) {
            std::fprintf(stderr,
                         "[click] %s btn=%d pos=(%.1f,%.1f) inside=%d picking=%d edges=%d pressed=%d\n",
                         action == GLFW_PRESS ? "press" : "release", button, st->m_mouse_x,
                         st->m_mouse_y, int(st->m_pointer_inside),
                         int(devtools::detail::picking()), st->m_window_resize_edges,
                         int(st->m_pressed));
        }

        // While the picker is armed, clicks belong to the inspector: the app's
        // own buttons and fields never see them, exactly like a browser.
        if (devtools::detail::picking()) {
            if (click_trace) std::fprintf(stderr, "[click] -> picker branch\n");
            if (action == GLFW_PRESS) {
                st->m_pressed = true;
            } else if (action == GLFW_RELEASE && st->m_pressed) {
                st->m_pressed = false;
                devtools::detail::select(
                    devtools::detail::pick(st->frame, st->m_mouse_x, st->m_mouse_y));
                st->m_dirty = true;
            }
            return;
        }

        // Raw secondary buttons for nodes that want them (terminal mouse
        // reporting, custom canvas controls). Returning true consumes the
        // event before the core's autoscroll/context-menu left/right paths.
        const auto offer_pointer_button = [&]() -> bool {
            const NodeId hit =
                input::hit_test(st->frame, st->m_mouse_x, st->m_mouse_y);
            for (NodeId cur = hit; cur != kInvalidNode; cur = st->frame.node(cur).parent) {
                Node& node = st->frame.node(cur);
                if (!node.on_pointer_button) continue;
                auto handler = node.on_pointer_button;
                if (handler(button, action, mods, st->m_mouse_x - node.rect.x,
                            st->m_mouse_y - node.rect.y)) {
                    st->m_needs_render = true;
                    return true;
                }
            }
            return false;
        };

        // Middle-click autoscroll works over every scroll viewport layout
        // creates. Press toggles it; the release never becomes a click.
        if (button == GLFW_MOUSE_BUTTON_MIDDLE) {
            if (offer_pointer_button()) return;
            if (action == GLFW_PRESS) {
                if (st->m_autoscroll_active) {
                    stop_autoscroll(*st);
                } else if (const NodeId target =
                               input::scroll_at(st->frame, st->m_mouse_x, st->m_mouse_y);
                           target != kInvalidNode) {
                    start_autoscroll(*st, target);
                }
                st->m_needs_render = true;
            }
            return;
        }
        if (action == GLFW_PRESS && st->m_autoscroll_active &&
            (button == GLFW_MOUSE_BUTTON_LEFT || button == GLFW_MOUSE_BUTTON_RIGHT)) {
            stop_autoscroll(*st);
        }

        if (action == GLFW_PRESS) {
            // A fresh press starts a new gesture. Drop any pointer handler still
            // bound from a previous gesture whose release never arrived (focus
            // loss or release outside the window), so moves cannot reach it.
            st->m_pointer_surface = kInvalidNode;
            st->m_pointer_surface_key.clear();
            // Frameless window edge resize takes precedence over any UI hit.
            // Recompute at the press point instead of trusting cached edges:
            // a stale nonzero value would swallow every press in the window.
            if (button == GLFW_MOUSE_BUTTON_LEFT && !st->window_native_titlebar() &&
                !st->window_is_maximized()) {
                st->m_window_resize_edges = window_resize_edges(*st);
            }
            if (button == GLFW_MOUSE_BUTTON_LEFT && !st->window_native_titlebar() &&
                !st->window_is_maximized() && st->m_window_resize_edges != 0) {
                if (st->m_wayland) {
#if defined(BAMBOO_GLFW_WAYLAND_SHELL)
                    bamboo_glfw_wayland_start_resize(w, st->m_window_resize_edges);
#endif
                    st->m_window_resize_edges = 0;
                    st->m_pressed = false;
                    st->m_needs_render = true;
                    return;
                }
                st->m_window_resizing = true;
                if (click_trace) {
                    std::fprintf(stderr, "[click] -> window-resize edges=%d\n",
                                 st->m_window_resize_edges);
                }
                st->m_window_resize_edges_active = st->m_window_resize_edges;
                int wx = 0, wy = 0, ww = 0, wh = 0;
                glfwGetWindowPos(w, &wx, &wy);
                glfwGetWindowSize(w, &ww, &wh);
                st->m_window_resize_start_x = wx;
                st->m_window_resize_start_y = wy;
                st->m_window_resize_start_w = ww;
                st->m_window_resize_start_h = wh;
                double cx = 0.0, cy = 0.0;
                glfwGetCursorPos(w, &cx, &cy);
                double root_x = (double)wx + cx;
                double root_y = (double)wy + cy;
#if defined(__linux__)
                int qx = 0, qy = 0;
                unsigned int qmask = 0;
                if (st->x11_pointer_at(qx, qy, qmask)) {
                    root_x = (double)qx;
                    root_y = (double)qy;
                }
#endif
                st->m_window_resize_start_cursor_x = root_x;
                st->m_window_resize_start_cursor_y = root_y;
                st->m_window_resize_start_time = glfwGetTime();
                st->m_window_resize_wm_active = false;
#if defined(__linux__)
                // Frameless edge resize: let the WM own it when it acts on
                // _NET_WM_MOVERESIZE (min-size/tile constraints included).
                // The loop poll falls back to the absolute manual geometry
                // below if the WM never moves the window.
                st->m_window_resize_wm_active = st->send_wm_moveresize(
                    AppState::wm_resize_direction(st->m_window_resize_edges_active), 1,
                    (int)std::lround(root_x), (int)std::lround(root_y));
                if (std::getenv("BAMBOO_DRAG_TRACE")) {
                    std::fprintf(stderr, "[drag] resize start wm=%d edges=%d root=(%.0f,%.0f)\n",
                                 int(st->m_window_resize_wm_active),
                                 st->m_window_resize_edges_active, root_x, root_y);
                }
#endif
                st->m_pressed = false;
                st->m_needs_render = true;
                return;
            }
            // A press outside an open overlay dismisses it before the gesture
            // is routed. Dropping the menu never swallows the press, so the
            // click still lands on whatever is under the pointer.
            if (button == GLFW_MOUSE_BUTTON_LEFT || button == GLFW_MOUSE_BUTTON_RIGHT) {
                if (input::dispatch_click_outside(st->frame, st->m_mouse_x, st->m_mouse_y)) {
                if (click_trace) std::fprintf(stderr, "[click] -> outside-dismiss (press swallowed)\n");
                clear_selection(st->frame);
                st->m_focused_edit.clear();
                st->m_focused_node = kInvalidNode;
                clear_surface_focus(*st);
                // A dismissal also cancels any gesture left over from the
                // overlay's own press, so a stale session cannot keep
                // swallowing later presses.
                st->m_drag.reset();
                st->m_pressed = false;
                st->m_dirty = true;
                st->m_needs_render = true;
                // The overlay was dismissed by this press: swallow it so it
                // does not also land on whatever sits behind the modal.
                return;
            }
            }

            if (button != GLFW_MOUSE_BUTTON_LEFT && button != GLFW_MOUSE_BUTTON_MIDDLE) {
                if (offer_pointer_button()) return;
            }

            // Focusable surfaces (full-app components) take keyboard focus on
            // press; a press anywhere else drops it, mirroring edit focus.
            if (button == GLFW_MOUSE_BUTTON_LEFT) {
                const NodeId hit =
                    input::hit_test(st->frame, st->m_mouse_x, st->m_mouse_y);
                const NodeId surface =
                    hit == kInvalidNode ? kInvalidNode : surface_ancestor(*st, hit);
                if (surface != kInvalidNode) {
                    focus_surface_node(*st, surface);
                    for (NodeId cur = surface; cur != kInvalidNode;
                         cur = st->frame.node(cur).parent) {
                        Node& handler_node = st->frame.node(cur);
                        if (handler_node.on_pointer_down) {
                            auto handler = handler_node.on_pointer_down;
                            // Only the focusable surface itself owns the
                            // press. An ancestor hook (the app root's
                            // global pointer-down observer) still runs, but
                            // must not capture the release and swallow every
                            // child button click inside the surface.
                            if (cur == surface) {
                                st->m_pointer_surface = cur;
                                st->m_pointer_surface_key = handler_node.key;
                                st->m_press_editable = cur;
                            }
                            handler(st->m_mouse_x - handler_node.rect.x,
                                    st->m_mouse_y - handler_node.rect.y);
                            break;
                        }
                    }
                    st->m_needs_render = true;
                } else {
                    clear_surface_focus(*st);
                }
            }

            // Double-click detection for nodes that opt in (sliders reset on
            // double-click). It runs before any drag/click gesture starts, and
            // the second press is consumed so it cannot also move the control.
            if (button == GLFW_MOUSE_BUTTON_LEFT) {
                const NodeId dbl = input::double_clickable_at(
                    st->frame, st->m_mouse_x, st->m_mouse_y);
                const double now = glfwGetTime();
                if (dbl != kInvalidNode) {
                    const Node& dn = st->frame.node(dbl);
                    const std::string click_key =
                        dn.key.empty() ? std::to_string(dbl) : dn.key;
                    const bool same =
                        !st->m_last_click_key.empty() &&
                        st->m_last_click_key == click_key &&
                        now - st->m_last_click_time >= 0.0 &&
                        now - st->m_last_click_time <= 0.4 &&
                        std::fabs(st->m_mouse_x - st->m_last_click_x) <= 8.0f &&
                        std::fabs(st->m_mouse_y - st->m_last_click_y) <= 8.0f;
                    if (same) {
                        std::function<void()> handler;
                        if (dn.drag_hooks) handler = dn.drag_hooks->on_double_click;
                        st->m_last_click_time = 0.0;
                        st->m_last_click_key.clear();
                        st->m_needs_render = true;
                        if (handler) handler();
                        return;
                    }
                    st->m_last_click_key = click_key;
                    st->m_last_click_time = now;
                    st->m_last_click_x = st->m_mouse_x;
                    st->m_last_click_y = st->m_mouse_y;
                } else {
                    st->m_last_click_time = 0.0;
                    st->m_last_click_key.clear();
                }
            }

            // The right button belongs to whichever node owns a context menu:
            // it never starts a drag, a selection or a click.
            if (button == GLFW_MOUSE_BUTTON_RIGHT) {
                const NodeId hit =
                    input::hit_test(st->frame, st->m_mouse_x, st->m_mouse_y);
                bool on_editable = false;
                for (NodeId cur = hit; cur != kInvalidNode;
                     cur = st->frame.node(cur).parent) {
                    if (st->frame.node(cur).editable) { on_editable = true; break; }
                }
                if (!on_editable) blur_editing(*st);
                st->m_dirty = true;
                st->m_needs_render = true;
                const bool handled =
                    input::dispatch_right_click(st->frame, st->m_mouse_x, st->m_mouse_y);
                if (click_trace) {
                    std::fprintf(stderr, "[click] -> right-click handled=%d\n", int(handled));
                }
                return;
            }
            if (button != GLFW_MOUSE_BUTTON_LEFT) return;
            st->m_pressed = true;
            st->m_press_x = st->m_mouse_x;
            st->m_press_y = st->m_mouse_y;
            st->m_selection_dragged = false;
            if (st->m_drag_node != kInvalidNode) {
                input::dispatch_drag_end(st->frame, st->m_drag_node,
                                         st->m_mouse_x, st->m_mouse_y);
            }
            st->m_drag_node = kInvalidNode;
            st->m_drag_node_key.clear();
            st->m_scroll_drag_node = kInvalidNode;
            st->m_splitter_node = kInvalidNode;
            st->m_splitter_drag.valid = false;
            st->m_resize_grip_node = kInvalidNode;
            st->m_resize_target_node = kInvalidNode;
            st->m_press_editable = kInvalidNode;
            // A gesture that ended without its own release (focus loss, release
            // outside the window) leaves paint offsets and the raised layer on
            // the traveling nodes. Rebuild so they start neutral again; the
            // reset below would otherwise leave them shifted and hard to hit.
            if (st->m_drag.active) {
                st->m_dirty = true;
            }
            st->m_drag.reset();

            if (const NodeId bar =
                    input::scrollbar_x_thumb_at(st->frame, st->m_mouse_x, st->m_mouse_y);
                bar != kInvalidNode) {
                st->m_scroll_drag_node = bar;
                st->m_scroll_drag_horizontal = true;
                if (click_trace) std::fprintf(stderr, "[click] -> scrollbar-x drag bar=%u\n", bar);
                st->m_scroll_drag_key = st->frame.node(bar).scroll_key;
                st->m_scroll_drag_x = st->m_mouse_x;
                st->m_scroll_drag_offset_x = st->frame.node(bar).scroll_offset_x;
                blur_editing(*st);
                st->m_needs_render = true;
                return;
            } else if (const NodeId bar =
                           input::scrollbar_thumb_at(st->frame, st->m_mouse_x, st->m_mouse_y);
                       bar != kInvalidNode) {
                st->m_scroll_drag_node = bar;
                st->m_scroll_drag_horizontal = false;
                if (click_trace) std::fprintf(stderr, "[click] -> scrollbar drag bar=%u\n", bar);
                st->m_scroll_drag_key = st->frame.node(bar).scroll_key;
                st->m_scroll_drag_y = st->m_mouse_y;
                st->m_scroll_drag_offset = st->frame.node(bar).scroll_offset;
                blur_editing(*st);
                st->m_needs_render = true;
                return;
            } else if (const NodeId splitter =
                           input::splitter_at(st->frame, st->m_mouse_x, st->m_mouse_y);
                       splitter != kInvalidNode) {
                st->m_splitter_node = splitter;
                if (click_trace) std::fprintf(stderr, "[click] -> splitter drag id=%u\n", splitter);
                if (!begin_splitter_drag(*st, splitter)) {
                    st->m_splitter_node = kInvalidNode;
                }
                // Press animations belong to the gesture, and a splitter press
                // neither rebuilds nor hit-tests hover: retarget them here so
                // the dots/capsule start morphing on the click itself instead
                // of waiting for the release to reset them.
                update_motion_press(*st, st->m_hover_node);
                blur_editing(*st);
                st->m_needs_render = true;
                return;
            } else if (const NodeId grip =
                           input::resize_grip_at(st->frame, st->m_mouse_x, st->m_mouse_y);
                       grip != kInvalidNode && st->frame.node(grip).parent != kInvalidNode &&
                       st->frame.node(st->frame.node(grip).parent).resizable) {
                blur_editing(*st);
                const NodeId target = st->frame.node(grip).parent;
                const Node& node = st->frame.node(target);
                st->m_resize_grip_node = grip;
                if (click_trace) std::fprintf(stderr, "[click] -> resize grip id=%u\n", grip);
                st->m_resize_target_node = target;
                st->m_resize_start_x = st->m_mouse_x;
                st->m_resize_start_y = st->m_mouse_y;
                st->m_resize_start_w = node.rect.w;
                st->m_resize_start_h = node.rect.h;
                return;
            } else if (input::link_at(st->frame, st->m_mouse_x, st->m_mouse_y) != nullptr) {
                blur_editing(*st);
            } else if (const NodeId draggable =
                           input::draggable_at(st->frame, st->m_mouse_x, st->m_mouse_y);
                       draggable != kInvalidNode) {
                // Drag surfaces (sliders) own the gesture, including the click
                // position that sets the first value.
                st->m_drag_node = draggable;
                st->m_drag_node_key = st->frame.node(draggable).key;
                if (click_trace) std::fprintf(stderr, "[click] -> drag surface id=%u\n", draggable);
                blur_editing(*st);
                input::dispatch_drag_begin(st->frame, draggable, st->m_mouse_x,
                                           st->m_mouse_y);
                input::dispatch_drag(st->frame, draggable, st->m_mouse_x, st->m_mouse_y);
            } else if (const NodeId item =
                           input::drag_source_at(st->frame, st->m_mouse_x, st->m_mouse_y);
                       item != kInvalidNode) {
                // A drag item owns the press. Nothing is consumed yet: until the
                // pointer travels past the threshold the gesture is still a
                // click, so the node's own on_click fires on release.
                st->m_drag.begin(st->frame, item, st->m_mouse_x, st->m_mouse_y);
                if (click_trace) std::fprintf(stderr, "[click] -> drag item id=%u\n", item);
                auto started = st->frame.node(item).on_drag_start;
                blur_editing(*st);
                if (started) started();
            } else if (const NodeId text =
                           input::text_at(st->frame, st->m_mouse_x, st->m_mouse_y);
                       text != kInvalidNode) {
                // Selectable text owns the press ahead of any hoverable
                // ancestor: text_at only matches when the deepest hit is a
                // selectable text node, so a hoverable row/card around a
                // paragraph must not swallow the anchor that starts a
                // selection (chrome labels opt out with selectable=false,
                // and interactive descendants covering the point make
                // text_at miss instead). Editable fields also take focus
                // and keep the release from clicking whatever is behind.
                const uint32_t offset =
                    caret_from_point(st->frame, text, st->m_mouse_x, st->m_mouse_y);
                selection = TextSelection{text, offset, text, offset, false};
                if (st->frame.node(text).editable) {
                    st->m_press_editable = text;
                    focus_editable(*st, text, st->m_mouse_x, st->m_mouse_y);
                } else {
                    const bool was_editing = !st->m_focused_edit.empty() ||
                                             st->m_focused_node != kInvalidNode;
                    st->m_focused_edit.clear();
                    st->m_focused_node = kInvalidNode;
                    if (was_editing) st->m_dirty = true;
                }
            } else if (input::hover_at(st->frame, st->m_mouse_x,
                                        st->m_mouse_y) != kInvalidNode) {
                // Interactive surfaces (buttons) own clicks, not text selection.
                blur_editing(*st);
            } else {
                blur_editing(*st);
            }
            st->m_needs_render = true;
        } else if (action == GLFW_RELEASE) {
            if (button != GLFW_MOUSE_BUTTON_LEFT && button != GLFW_MOUSE_BUTTON_MIDDLE) {
                if (offer_pointer_button()) return;
                return;
            }
            if (st->m_window_resizing) {
                st->m_window_resizing = false;
                st->m_window_resize_wm_active = false;
                st->m_window_resize_edges_active = 0;
                st->m_window_resize_edges = 0;
                st->m_pressed = false;
                st->m_needs_render = true;
                update_cursor(*st);
                return;
            }
            if (st->m_pressed) {
                if (st->m_scroll_drag_node != kInvalidNode) {
                    if (click_trace) std::fprintf(stderr, "[click] release: end scrollbar drag\n");
                    st->m_scroll_drag_node = kInvalidNode;
                    st->m_scroll_drag_key.clear();
                    st->m_pressed = false;
                    st->m_needs_render = true;
                    return;
                }
                if (st->m_splitter_node != kInvalidNode) {
                    if (click_trace) std::fprintf(stderr, "[click] release: end splitter drag\n");
                    st->m_splitter_node = kInvalidNode;
                    st->m_splitter_drag.valid = false;
                    st->m_pressed = false;
                    update_motion_press(*st, st->m_hover_node);
                    st->m_needs_render = true;
                    return;
                }
                if (st->m_resize_target_node != kInvalidNode) {
                    if (click_trace) std::fprintf(stderr, "[click] release: end resize grip\n");
                    st->m_resize_grip_node = kInvalidNode;
                    st->m_resize_target_node = kInvalidNode;
                    st->m_pressed = false;
                    st->m_needs_render = true;
                    return;
                }
                if (st->m_pointer_surface != kInvalidNode) {
                    if (click_trace) std::fprintf(stderr, "[click] release: end pointer surface id=%u\n", st->m_pointer_surface);
                    if (st->m_pointer_surface < st->frame.node_count()) {
                        Node& node = st->frame.node(st->m_pointer_surface);
                        if (node.on_pointer_up) {
                            auto handler = node.on_pointer_up;
                            handler(st->m_mouse_x - node.rect.x, st->m_mouse_y - node.rect.y);
                        }
                    }
                    st->m_pointer_surface = kInvalidNode;
                    st->m_pointer_surface_key.clear();
                    st->m_pressed = false;
                    st->m_needs_render = true;
                    return;
                }
                if (st->m_drag_node != kInvalidNode) {
                    if (click_trace) std::fprintf(stderr, "[click] release: end drag surface id=%u\n", st->m_drag_node);
                    const NodeId drag_id = st->m_drag_node;
                    input::dispatch_drag(st->frame, drag_id, st->m_mouse_x, st->m_mouse_y);
                    input::dispatch_drag_end(st->frame, drag_id, st->m_mouse_x, st->m_mouse_y);
                    st->m_drag_node = kInvalidNode;
                    st->m_drag_node_key.clear();
                    st->m_pressed = false;
                    update_motion_press(*st, st->m_hover_node);
                    st->m_needs_render = true;
                    return;
                }
                if (st->m_drag.active) {
                    // Resolve the drop, then rebuild: the paint offsets and the
                    // raised layer belong to the old tree.
                    const bool dropped = st->m_drag.moved;
                    if (click_trace) std::fprintf(stderr, "[click] release: drag-drop moved=%d\n", int(dropped));
                    finish_drag_drop(*st);
                    st->m_pressed = false;
                    st->m_dirty = true;
                    st->m_needs_render = true;
                    if (dropped) return;
                }

                // Use the release position too: events may be lost when the
                // cursor leaves the field/window during a drag.
                const bool moved =
                    std::fabs(st->m_mouse_x - st->m_press_x) > 2.0f ||
                    std::fabs(st->m_mouse_y - st->m_press_y) > 2.0f;
                if (moved && selection.anchor_node != kInvalidNode &&
                    selection.anchor_node < st->frame.node_count()) {
                    if (const NodeId hit = input::text_at(st->frame, st->m_mouse_x,
                                                          st->m_mouse_y);
                        hit != kInvalidNode) {
                        selection.focus_node = hit;
                        selection.focus =
                            caret_from_point(st->frame, hit, st->m_mouse_x, st->m_mouse_y);
                    } else if (selection.focus_node == selection.anchor_node) {
                        selection.focus = caret_from_point(st->frame, selection.anchor_node,
                                                           st->m_mouse_x, st->m_mouse_y);
                    }
                    selection.active = !selection.empty();
                    if (selection.focus_node == st->m_focused_node) {
                        if (auto it = st->m_edits.find(st->m_focused_edit);
                            it != st->m_edits.end()) {
                            it->second.caret = selection.focus;
                            st->frame.node(selection.focus_node).caret = selection.focus;
                        }
                    }
                    st->m_selection_dragged = true;
                } else if (!st->m_selection_dragged) {
                    clear_selection(st->frame);
                }
                st->m_pressed = false;
                const bool on_editable = st->m_press_editable != kInvalidNode;
                st->m_press_editable = kInvalidNode;
                // Copy click-motion state before the handler can rebuild the frame.
                std::string click_anim_key;
                bool click_anim_toggle = false;
                if (!on_editable) {
                    if (const NodeId cid = input::clickable_at(
                            st->frame, st->m_mouse_x, st->m_mouse_y);
                        cid != kInvalidNode) {
                        const Node& cn = st->frame.node(cid);
                        if (cn.motion_on_click && !cn.motion_click_key.empty()) {
                            click_anim_key = cn.motion_click_key;
                            click_anim_toggle = cn.motion_click_toggle;
                        }
                    }
                }
                const bool clicked =
                    !on_editable &&
                    input::dispatch_click(st->frame, st->m_mouse_x, st->m_mouse_y);
                if (!click_anim_key.empty()) {
                    if (click_anim_toggle) {
                        st->anim().toggle_target(click_anim_key);
                    } else {
                        st->anim().snap(click_anim_key, 0.0f);
                        st->anim().set_target(click_anim_key, 1.0f);
                    }
                }
                if (click_trace) {
                    std::fprintf(stderr, "[click] -> dispatch_click handled=%d on_editable=%d\n",
                                 int(clicked), int(on_editable));
                }
                st->m_needs_render = true;
            }
        }
    });
    glfwSetScrollCallback(window, [](GLFWwindow* w, double xoffset, double yoffset) {
        auto* st = state_of(w);
        bench::input_event(3);
        if (st->m_autoscroll_active) stop_autoscroll(*st);
        if (st->m_logical_h <= 0.0f) return;
        // Raw wheel handlers (terminal mouse reporting / scrollback) win over
        // scroll containers; the nearest ancestor with a handler sees it.
        {
            const NodeId hit =
                input::hit_test(st->frame, st->m_mouse_x, st->m_mouse_y);
            for (NodeId cur = hit; cur != kInvalidNode; cur = st->frame.node(cur).parent) {
                if (!st->frame.node(cur).on_wheel) continue;
                auto handler = st->frame.node(cur).on_wheel;
                if (handler(float(xoffset), float(yoffset))) return;
                break;
            }
        }
        const NodeId target = input::scroll_at(st->frame, st->m_mouse_x, st->m_mouse_y);
        if (target == kInvalidNode || target >= st->frame.node_count()) return;
        Node& node = st->frame.node(target);

        // A trackpad swipe and shift + wheel both mean "sideways" once the
        // viewport actually overflows on that axis.
        const bool shift = glfwGetKey(w, GLFW_KEY_LEFT_SHIFT) == GLFW_PRESS ||
                           glfwGetKey(w, GLFW_KEY_RIGHT_SHIFT) == GLFW_PRESS;
        const bool across = node.scroll_max_x > 0.0f && (xoffset != 0.0 || shift);
        // One notch is about five text lines. The host eases the viewport
        // toward the accumulated target, so consecutive notches pile up like a
        // trackpad flick instead of snapping once per event.
        constexpr float kStep = 96.0f;
        if (across) {
            const float delta = float(xoffset != 0.0 ? xoffset : -yoffset) * kStep;
            const float base =
                node.scroll_animating_x ? node.scroll_target_x : node.scroll_offset_x;
            node.scroll_target_x = std::clamp(base + delta, 0.0f, node.scroll_max_x);
            node.scroll_animating_x = node.scroll_target_x != node.scroll_offset_x;
            st->m_scroll_targets_x[node.scroll_key] = node.scroll_target_x;
            if (node.scroll_animating_x || node.scroll_animating) {
                st->m_scroll_active = true;
            }
            st->m_needs_render = true;
            return;
        }

        if (yoffset == 0.0) return;
        const float base = node.scroll_animating ? node.scroll_target : node.scroll_offset;
        node.scroll_target =
            std::clamp(base - float(yoffset) * kStep, 0.0f, node.scroll_max);
        node.scroll_animating = node.scroll_target != node.scroll_offset;
        if (std::getenv("BAMBOO_SCROLL_TRACE")) {
            std::fprintf(stderr,
                         "[wheel] target=%u y=%.2f x=%.2f base=%.1f off=%.1f -> %.1f\n",
                         target, yoffset, xoffset, base, node.scroll_offset,
                         node.scroll_target);
        }

        // Virtualized windows are rebuilt from the smooth-scroll loop once
        // the current offset actually leaves the built row span. Checking the
        // wheel target here rebuilt on every notch (and before the glide even
        // reached the edge), turning a flick into a full app rebuild per wheel
        // event instead of a steady glide.
        st->m_scroll_targets[node.scroll_key] = node.scroll_target;
        if (node.scroll_animating) st->m_scroll_active = true;
        st->m_needs_render = true;
    });
    // Losing focus ends an autoscroll session and blurs the IME client; the
    // pointer is no longer over the window and the page must not keep moving.
    glfwSetWindowFocusCallback(window, [](GLFWwindow* w, int focused) {
        auto* st = state_of(w);
        st->m_window_focused = focused != GLFW_FALSE;
        if (!st->m_window_focused) {
            if (st->m_autoscroll_active) stop_autoscroll(*st);
        }
        st->m_ime_context_dirty = true;
        if (!st->m_window_focused) st->m_dirty = true;
        ime_sync_focus(*st);
    });
    glfwSetCharCallback(window, [](GLFWwindow* w, unsigned int codepoint) {
        // Ctrl/Super+key chords are commands, not text: GLFW still delivers
        // a character for them (Ctrl+0 arriving as '0'), which would leak
        // digits/punctuation into fields and surfaces. AltGr is a different
        // physical key and stays unaffected.
        if (glfwGetKey(w, GLFW_KEY_LEFT_CONTROL) == GLFW_PRESS ||
            glfwGetKey(w, GLFW_KEY_RIGHT_CONTROL) == GLFW_PRESS ||
            glfwGetKey(w, GLFW_KEY_LEFT_SUPER) == GLFW_PRESS ||
            glfwGetKey(w, GLFW_KEY_RIGHT_SUPER) == GLFW_PRESS) {
            return;
        }
        auto* st = state_of(w);
        // A captured global shortcut swallows the text it would have produced
        // until the next key event starts a new text phase.
        if (st->m_suppress_char) return;
        // While an IME composition is active, raw characters never reach the
        // field or surface; committed text arrives through the IME callback.
        if (st->m_ime.composing()) return;
        if (st->m_focused_surface != kInvalidNode &&
            offer_char_to_surface(*st, codepoint)) {
            return;
        }
        if (st->m_focused_edit.empty() || codepoint < 32) return;
        const NodeId node_id = focused_node(*st);
        const auto it = st->m_edits.find(st->m_focused_edit);
        if (node_id == kInvalidNode || it == st->m_edits.end()) return;

        AppState::EditState& edit = it->second;
        edit.multiline = st->frame.node(node_id).multiline;
        edit.history.push({edit.text, edit.caret, edit.caret}, "type");
        if (has_selection(st->frame, node_id)) erase_selection(*st, node_id, edit);
        if (edit.overwrite && edit.caret < edit.text.size()) {
            const uint32_t next = next_byte(edit.text, edit.caret);
            edit.text.erase(edit.caret, next - edit.caret);
        }

        std::string encoded;
        append_utf8(encoded, codepoint);
        edit.text.insert(edit.caret, encoded);
        edit.caret += uint32_t(encoded.size());
        edit.anchor = edit.caret;
        clear_selection(st->frame);
        notify_text_change(*st, node_id, edit.text);
        st->m_dirty = true;
        reset_caret_blink(*st);
    });
    glfwSetKeyCallback(window, [](GLFWwindow* w, int key, int scancode, int action, int mods) {
        if (action != GLFW_PRESS && action != GLFW_REPEAT) return;
        auto* st = state_of(w);
        bench::input_event(2);
        // Every key press starts a new text phase; a capture handler below can
        // suppress the character events it would produce.
        st->m_suppress_char = false;
        // Focusable surfaces draw their own caret: typing restarts the blink.
        if (st->m_focused_surface != kInvalidNode) reset_caret_blink(*st);
        // The inspector is a window of its own, started on demand.
        if (key == GLFW_KEY_F12 && action == GLFW_PRESS) {
            (void)devtools::toggle();
            return;
        }
        if (st->m_hot) {
            // F5 forces a rebuild; Esc only dismisses the error panel, and falls
            // through to closing the window when there is nothing to dismiss.
            const hot::Key hot_key = key == GLFW_KEY_F5
                                         ? hot::Key::Reload
                                         : (key == GLFW_KEY_ESCAPE ? hot::Key::Dismiss
                                                                   : hot::Key::None);
            if (st->m_hot->handle_key(hot_key)) return;
        }
        if (key == GLFW_KEY_ESCAPE && devtools::detail::picking()) {
            // Esc leaves inspect mode before it means "close the window".
            devtools::detail::set_picking(false);
            st->m_dirty = true;
            return;
        }
        if (key == GLFW_KEY_ESCAPE && st->m_autoscroll_active) {
            // Esc stops autoscroll and does not also close the window.
            stop_autoscroll(*st);
            return;
        }
        // IME routing runs before global shortcuts, surfaces and fields:
        // consumed composition keys never trigger app shortcuts or insert raw
        // characters. Navigation/edit keys the engine declines pass through.
        if (!st->m_focused_edit.empty() || st->m_focused_surface != kInvalidNode) {
            ime_sync_focus(*st);
            ime::ImeKeyEvent ime_event;
            ime_event.key = key;
            ime_event.scancode = scancode;
            ime_event.action = action;
            ime_event.mods = mods;
#if defined(__linux__)
            ime_event.keyval =
                ime::keyval_from_x11_display(st->m_x11_display, scancode, mods);
#endif
            if (ime_event.keyval == 0) {
                ime_event.keyval = ime::keyval_from_key(key, mods);
            }
            const ime::ImeKeyResult ime_result = st->m_ime.process_key_event(ime_event);
            if (ime_result.handled) {
                st->m_suppress_char = ime_result.suppress_text;
                st->m_ime_context_dirty = true;
                return;
            }
        }
        // Application-level hooks run in the capture phase: before surfaces,
        // editable fields and the core editing shortcuts. Returning handled
        // consumes the key for every later stage; suppress_text also drops the
        // character event it would produce.
        if (!st->m_global_key_handlers.empty()) {
            GlobalKeyEvent event;
            event.key = key;
            event.scancode = scancode;
            event.action = action;
            event.mods = mods;
            for (const auto& [id, handler] : st->m_global_key_handlers) {
                if (!handler) continue;
                const KeyResult result = handler(event);
                if (!result.handled) continue;
                st->m_suppress_char = result.suppress_text;
                return;
            }
        }
        // A focused surface (full-app component) sees the key first; a
        // handler returning true consumes it before edit fields/shortcuts.
        if (st->m_focused_surface != kInvalidNode &&
            offer_key_to_surface(*st, key, action, mods)) {
            return;
        }
        if (key == GLFW_KEY_ESCAPE && !st->m_focused_edit.empty()) {
            // Esc while editing cancels the field (and any on_escape handler
            // walking up from the focused node); it never closes the window.
            std::function<void()> escape_handler;
            const NodeId focused = focused_node(*st);
            for (NodeId cur = focused; cur != kInvalidNode;
                 cur = st->frame.node(cur).parent) {
                if (st->frame.node(cur).on_escape) {
                    escape_handler = st->frame.node(cur).on_escape;
                    break;
                }
            }
            blur_editing(*st);
            st->m_dirty = true;
            st->m_needs_render = true;
            if (escape_handler) {
                escape_handler();
            }
            return;
        }
        const NodeId node_id = focused_node(*st);
        TextSelection& selection = st->frame.selection();
        const bool command = (mods & (GLFW_MOD_CONTROL | GLFW_MOD_SUPER)) != 0;

        // Copying does not require an editable field: a selection in normal
        // text (title, markdown, labels) goes to the system clipboard too.
        if (command && key == GLFW_KEY_C) {
            if (node_id != kInvalidNode && has_selection(st->frame, node_id)) {
                if (shortcut_allowed(st->frame, node_id, Shortcut::Copy)) {
                    const std::string copy = selected_text(*st, node_id);
                    if (!copy.empty()) glfwSetClipboardString(w, copy.c_str());
                }
            } else if (selection.active && selection.anchor_node != kInvalidNode &&
                       selection.anchor_node < st->frame.node_count() &&
                       selection.focus_node < st->frame.node_count() &&
                       shortcut_allowed(st->frame, selection.anchor_node, Shortcut::Copy)) {
                const std::string source = extract_selection_text(st->frame, selection);
                if (!source.empty()) {
                    glfwSetClipboardString(w, source.c_str());
                }
            }
            return;
        }

        if (st->m_focused_edit.empty()) return;

        const auto it = st->m_edits.find(st->m_focused_edit);
        if (node_id == kInvalidNode || it == st->m_edits.end()) return;
        AppState::EditState& edit = it->second;
        edit.multiline = st->frame.node(node_id).multiline;
        bool changed = false;
        bool text_changed = false;
        auto record_history = [&](std::string_view token) {
            edit.history.push({edit.text, edit.caret, edit.caret}, token);
        };
        auto apply_history = [&](bool redo) -> bool {
            const bool ok = redo ? ime::ime_editable_redo(edit)
                                 : ime::ime_editable_undo(edit);
            if (!ok) return false;
            clear_selection(st->frame);
            if (edit.anchor != edit.caret) {
                selection.anchor_node = node_id;
                selection.focus_node = node_id;
                selection.anchor = edit.anchor;
                selection.focus = edit.caret;
                selection.active = true;
            }
            st->frame.node(node_id).caret = edit.caret;
            ime::ime_clear_node_preedit(st->frame.node(node_id));
            notify_text_change(*st, node_id, edit.text);
            st->m_dirty = true;
            st->m_needs_render = true;
            reset_caret_blink(*st);
            return true;
        };
        auto move_caret = [&](uint32_t target) {
            if (target == edit.caret) return;
            edit.history.seal();
            if ((mods & GLFW_MOD_SHIFT) != 0) {
                if (!selection.active || !selection.single_node() ||
                    selection.anchor_node != node_id) {
                    selection.anchor_node = node_id;
                    selection.focus_node = node_id;
                    selection.anchor = edit.caret;
                }
                selection.focus = target;
                selection.active = selection.anchor != selection.focus;
            } else {
                clear_selection(st->frame);
            }
            edit.caret = target;
            edit.anchor = target;
            st->frame.node(node_id).caret = target;
            changed = true;
        };

        if (command) {
            // System editing shortcuts. Global policy and the focused node's
            // own mask are both checked, so one input can opt out of Ctrl+A
            // without disabling it for the rest of the app.
            if (key == GLFW_KEY_Z) {
                apply_history((mods & GLFW_MOD_SHIFT) != 0);
                return;
            }
            if (key == GLFW_KEY_Y) {
                apply_history(true);
                return;
            }
            if (key == GLFW_KEY_A) {
                if (shortcut_allowed(st->frame, node_id, Shortcut::SelectAll)) {
                    select_all(*st, node_id, edit);
                    edit.caret = uint32_t(edit.text.size());
                    edit.anchor = 0;
                    st->frame.node(node_id).caret = edit.caret;
                    edit.history.seal();
                    reset_caret_blink(*st);
                }
                return;
            }
            if (key == GLFW_KEY_X) {
                if (shortcut_allowed(st->frame, node_id, Shortcut::Cut) &&
                    has_selection(st->frame, node_id)) {
                    const std::string copy = selected_text(*st, node_id);
                    if (!copy.empty()) glfwSetClipboardString(w, copy.c_str());
                    record_history("");
                    erase_selection(*st, node_id, edit);
                    edit.anchor = edit.caret;
                    notify_text_change(*st, node_id, edit.text);
                    st->m_dirty = true;
                    text_changed = true;
                    changed = true;
                }
                return;
            }
            if (key == GLFW_KEY_V) {
                if (shortcut_allowed(st->frame, node_id, Shortcut::Paste)) {
                    if (const char* clipboard = glfwGetClipboardString(w); clipboard && *clipboard) {
                        record_history("");
                        if (has_selection(st->frame, node_id)) {
                            erase_selection(*st, node_id, edit);
                        }
                        const std::string paste = clipboard_text(
                            clipboard, st->frame.node(node_id).multiline);
                        edit.text.insert(edit.caret, paste);
                        edit.caret += uint32_t(paste.size());
                        edit.anchor = edit.caret;
                        clear_selection(st->frame);
                        notify_text_change(*st, node_id, edit.text);
                        st->m_dirty = true;
                        text_changed = true;
                        changed = true;
                    }
                }
                return;
            }
            return;
        }

        switch (key) {
            case GLFW_KEY_INSERT:
                edit.overwrite = !edit.overwrite;
                st->m_needs_render = true;
                return;
            case GLFW_KEY_BACKSPACE:
                if (has_selection(st->frame, node_id)) {
                    record_history("erase");
                    erase_selection(*st, node_id, edit);
                    changed = true;
                    text_changed = true;
                } else if (edit.caret > 0) {
                    record_history("erase");
                    const uint32_t previous = previous_byte(edit.text, edit.caret);
                    edit.text.erase(previous, edit.caret - previous);
                    edit.caret = previous;
                    changed = true;
                    text_changed = true;
                }
                break;
            case GLFW_KEY_DELETE:
                if (has_selection(st->frame, node_id)) {
                    record_history("erase");
                    erase_selection(*st, node_id, edit);
                    changed = true;
                    text_changed = true;
                } else if (edit.caret < edit.text.size()) {
                    record_history("erase");
                    const uint32_t next = next_byte(edit.text, edit.caret);
                    edit.text.erase(edit.caret, next - edit.caret);
                    changed = true;
                    text_changed = true;
                }
                break;
            case GLFW_KEY_ENTER:
            case GLFW_KEY_KP_ENTER: {
                // A form or a field can claim Enter (e.g. "send message").
                // Walk up from the focused text node so a field that wraps its
                // editor can own the shortcut without extra plumbing.
                std::function<void()> enter_handler;
                for (NodeId cur = node_id; cur != kInvalidNode;
                     cur = st->frame.node(cur).parent) {
                    if (st->frame.node(cur).on_enter) {
                        enter_handler = st->frame.node(cur).on_enter;
                        break;
                    }
                }
                if (enter_handler) {
                    st->m_dirty = true;
                    enter_handler();
                    return;
                }
                if (!st->frame.node(node_id).multiline) break;
                record_history("");
                if (has_selection(st->frame, node_id)) {
                    erase_selection(*st, node_id, edit);
                }
                edit.text.insert(edit.caret, 1, '\n');
                ++edit.caret;
                clear_selection(st->frame);
                changed = true;
                text_changed = true;
                break;
            }
            case GLFW_KEY_LEFT:
            case GLFW_KEY_RIGHT:
            case GLFW_KEY_HOME:
            case GLFW_KEY_END:
                if (key == GLFW_KEY_LEFT && edit.caret > 0) {
                    move_caret(previous_byte(edit.text, edit.caret));
                } else if (key == GLFW_KEY_RIGHT) {
                    move_caret(next_byte(edit.text, edit.caret));
                } else if (key == GLFW_KEY_HOME) {
                    move_caret(line_start_byte(edit.text, edit.caret));
                } else if (key == GLFW_KEY_END) {
                    move_caret(line_end_byte(edit.text, edit.caret));
                }
                break;
            case GLFW_KEY_UP:
            case GLFW_KEY_DOWN:
                if (st->frame.node(node_id).multiline) {
                    move_caret(vertical_caret(st->frame.node(node_id), edit.caret,
                                              key == GLFW_KEY_UP ? -1 : 1));
                }
                break;
            default: break;
        }

        if (changed) {
            if (text_changed) {
                edit.anchor = edit.caret;
                notify_text_change(*st, node_id, edit.text);
                st->m_dirty = true;
            } else {
                // Caret/selection moved inside a scrollable field: rebuild so
                // ensure_caret_visible can pan horizontally/vertically.
                for (NodeId cur = node_id; cur != kInvalidNode;
                     cur = st->frame.node(cur).parent) {
                    const Node& ancestor = st->frame.node(cur);
                    if (ancestor.style.scroll.enabled &&
                        (ancestor.scroll_max > 0.0f || ancestor.scroll_max_x > 0.0f)) {
                        st->m_dirty = true;
                        break;
                    }
                }
            }
            reset_caret_blink(*st);
        }
    });



    // A run configuration can ask for the inspector without touching app code.
    if (devtools::enabled()) devtools::open();

    // IME startup is deliberately off the first-frame critical path: the
    // backend is started once the first frame is on screen. Until then normal
    // key/char events still type text, and ImeService replays the focused
    // client/cursor/surrounding state when an async backend becomes Active.
    bool ime_start_attempted = false;
    const auto start_ime = [&]() {
        if (ime_start_attempted) return;
        ime_start_attempted = true;
        state.m_startup.marks.ime_start_begin = since_process_start();
        const auto ime_begin = std::chrono::steady_clock::now();
        state.m_ime.set_wake_callback([] { glfwPostEmptyEvent(); });
        ime::ImeHostContext host;
        host.x11_display = state.m_x11_display;
        host.x11_window = state.m_x11_window;
        host.wayland = state.m_wayland;
#if defined(_WIN32)
        host.win32_hwnd = state.m_window_handle.win32_hwnd;
#endif
        std::string ime_start_error;
        const bool ime_ok = state.m_ime.start(host, &ime_start_error);
        state.m_startup.ime = elapsed_ms(ime_begin);
        state.m_startup.marks.ime_start_end = since_process_start();
        if (!ime_ok) {
            BAMBOO_WARN("ime: start failed (%s); continuing without IME",
                        ime_start_error.c_str());
        } else if (!ime_start_error.empty()) {
            BAMBOO_WARN("ime: %s", ime_start_error.c_str());
        } else if (state.m_ime.started()) {
            BAMBOO_INFO("ime: backend '%s' active",
                        std::string(state.m_ime.backend_name()).c_str());
        }
    };

    bool gpu_ready = false;
    bool was_iconified = false;
    detail::WaitPacer wait_pacer;
    while (!glfwWindowShouldClose(window)) {
        // Frame benchmark trace: the iteration start is the real frame start
        // (build + layout happen before draw_frame), and the counters snapshot
        // has to precede the rebuild for its deltas to be non-zero.
        g_bench_frame_begin = std::chrono::steady_clock::now();
        if (bench::frame_log_enabled()) g_bench_counters_before = bench::counters();
#if defined(__linux__)
        state.pump_xi_events();
#endif
        glfwPollEvents();
        // IME is lazy: start the selected backend on the first editable/surface
        // focus instead of at boot. Basic typing works before that, and apps
        // with no text input never load optional IME libraries at all.
        if (!ime_start_attempted) {
            bool wants_ime = !state.m_focused_edit.empty();
            if (!wants_ime && state.m_focused_surface != kInvalidNode &&
                state.m_focused_surface < state.frame.node_count()) {
                const Node& focus_node = state.frame.node(state.m_focused_surface);
                wants_ime = focus_node.ime_enabled && focus_node.focusable;
            }
            if (wants_ime) start_ime();
        }
        // Drain backend worker events (commit/preedit/candidates), keep the
        // active client/focus in sync and refresh surrounding/cursor context.
        if (state.m_ime.poll()) {
            state.m_dirty = true;
            state.m_ime_context_dirty = true;
        }
        if (state.m_scroll_active) state.m_ime_context_dirty = true;
        ime_sync_focus(state);
        ime_update_context(state);
        {
            const bool iconified = glfwGetWindowAttrib(window, GLFW_ICONIFIED) != 0;
            if (iconified && !was_iconified && gpu_ready) state.m_renderer.trim_memory();
            was_iconified = iconified;
        }
        // Recover from a missed button-release (cursor leaving the window, focus
        // change, compositor grab): otherwise the frameless resize/drag state
        // stays latched and the UI stops receiving clicks.
        bool resize_still_pressed =
            glfwGetMouseButton(window, GLFW_MOUSE_BUTTON_LEFT) == GLFW_PRESS;
#if defined(__linux__)
        // Each query is a round trip to the X server: ask only when needed.
        if (state.m_window_resizing) {
            // Under a WM grab the release may never reach GLFW's cached
            // button state; XQueryPointer reports the real device button.
            int qx = 0, qy = 0;
            unsigned int qmask = 0;
            if (state.x11_pointer_at(qx, qy, qmask)) {
                resize_still_pressed = (qmask & 0x100u) != 0; // Button1Mask
            }
        }
#endif
        if (state.m_window_resizing && !resize_still_pressed) {
            state.m_window_resizing = false;
            state.m_window_resize_wm_active = false;
            state.m_window_resize_edges_active = 0;
            state.m_window_resize_edges = 0;
            state.m_pressed = false;
            if (std::getenv("BAMBOO_CLICK_TRACE")) {
                std::fprintf(stderr, "[click] recovered lost release (window-resize latch)\n");
            }
            update_cursor(state);
            state.m_needs_render = true;
        }
        if (state.m_pressed &&
            glfwGetMouseButton(window, GLFW_MOUSE_BUTTON_LEFT) != GLFW_PRESS &&
            !state.m_window_resizing && !state.m_dragging &&
            state.m_resize_target_node == kInvalidNode &&
            state.m_scroll_drag_node == kInvalidNode && state.m_splitter_node == kInvalidNode) {
            if (state.m_drag_node != kInvalidNode) {
                input::dispatch_drag_end(state.frame, state.m_drag_node, state.m_mouse_x,
                                         state.m_mouse_y);
                state.m_drag_node = kInvalidNode;
                state.m_drag_node_key.clear();
            }
            state.m_pressed = false;
            if (std::getenv("BAMBOO_CLICK_TRACE")) {
                std::fprintf(stderr, "[click] recovered lost release (pressed latch)\n");
            }
            state.m_needs_render = true;
        }
        if (state.m_dragging) {
            // Absolute root pointer. On X11 query the root directly: during
            // a WM-owned moveresize the pointer is grabbed away from this
            // window, so client coords and GLFW's cached button state lag or
            // never see the release. XQueryPointer reports the real device.
            double root_x = 0.0, root_y = 0.0;
            bool pressed = false;
            bool queried = false;
#if defined(__linux__)
            {
                int qx = 0, qy = 0;
                unsigned int qmask = 0;
                if (state.x11_pointer_at(qx, qy, qmask)) {
                    root_x = (double)qx;
                    root_y = (double)qy;
                    pressed = (qmask & 0x100u) != 0; // Button1Mask
                    queried = true;
                }
            }
#endif
            if (!queried) {
                int wx0 = 0, wy0 = 0;
                glfwGetWindowPos(window, &wx0, &wy0);
                double cx = 0.0, cy = 0.0;
                glfwGetCursorPos(window, &cx, &cy);
                root_x = (double)wx0 + cx;
                root_y = (double)wy0 + cy;
                pressed =
                    glfwGetMouseButton(window, GLFW_MOUSE_BUTTON_LEFT) == GLFW_PRESS;
            }
            if (!pressed) {
                state.m_dragging = false;
                state.m_drag_wm_active = false;
                if (std::getenv("BAMBOO_DRAG_TRACE")) {
                    std::fprintf(stderr, "[drag] end (button released)\n");
                }
            } else {
                int wx_now = 0, wy_now = 0;
                glfwGetWindowPos(window, &wx_now, &wy_now);
                const double wanted_dx = root_x - state.m_drag_start_root_x;
                const double wanted_dy = root_y - state.m_drag_start_root_y;
                bool wm_handling = false;
                if (state.m_drag_wm_active) {
                    const double wanted = std::abs(wanted_dx) + std::abs(wanted_dy);
                    const double moved =
                        std::abs((double)wx_now - state.m_drag_origin_x) +
                        std::abs((double)wy_now - state.m_drag_origin_y);
                    const bool wm_ignored =
                        glfwGetTime() - state.m_drag_start_time > 0.08 &&
                        wanted > 24.0 && moved < 2.0;
                    wm_handling = !wm_ignored;
                    if (wm_ignored) {
                        state.m_drag_wm_active = false;
                        // The WM sometimes misses the first request (button
                        // state race right after press). Resend from the
                        // current pointer before giving up on WM-owned
                        // dragging: only the WM gives snapping, tiling and
                        // movement past the screen edges.
#if defined(__linux__)
                        if (state.m_drag_wm_retries < 2) {
                            ++state.m_drag_wm_retries;
                            state.m_drag_wm_active = state.send_wm_moveresize(
                                8, 1, (int)std::lround(root_x),
                                (int)std::lround(root_y));
                            state.m_drag_start_time = glfwGetTime();
                            // Re-anchor to the present position so neither the
                            // WM nor the fallback applies the skipped delta.
                            state.m_drag_origin_x = wx_now;
                            state.m_drag_origin_y = wy_now;
                            state.m_drag_start_root_x = root_x;
                            state.m_drag_start_root_y = root_y;
                            wm_handling = state.m_drag_wm_active;
                            if (std::getenv("BAMBOO_DRAG_TRACE")) {
                                std::fprintf(stderr, "[drag] wm moveresize retry %d -> wm=%d\n",
                                             state.m_drag_wm_retries,
                                             int(state.m_drag_wm_active));
                            }
                        } else if (std::getenv("BAMBOO_DRAG_TRACE")) {
                            std::fprintf(stderr, "[drag] wm moveresize ignored -> manual fallback\n");
                        }
#endif
                    }
                }
                if (!wm_handling) {
                    if (!state.m_drag_unmax_restored && state.window_is_maximized() &&
                        (std::abs(wanted_dx) > 4.0 || std::abs(wanted_dy) > 4.0)) {
                        state.m_drag_unmax_restored = true;
                        // Manual fallback cannot move a maximized window:
                        // restore it, keeping the grab point at the same
                        // proportional spot (as a WM drag-unmaximize does),
                        // then continue absolute from there with no jump
                        // and no lost displacement.
                        int max_w = 0, max_h = 0;
                        glfwGetWindowSize(window, &max_w, &max_h);
                        glfwRestoreWindow(window);
                        int rwx = 0, rwy = 0, rww = 0, rhh = 0;
                        glfwGetWindowPos(window, &rwx, &rwy);
                        glfwGetWindowSize(window, &rww, &rhh);
                        const double frac_x =
                            max_w > 0
                                ? std::clamp((state.m_drag_start_root_x -
                                              state.m_drag_origin_x) /
                                                 (double)max_w,
                                             0.0, 1.0)
                                : 0.5;
                        const double frac_y =
                            max_h > 0
                                ? std::clamp((state.m_drag_start_root_y -
                                              state.m_drag_origin_y) /
                                                 (double)max_h,
                                             0.0, 1.0)
                                : 0.5;
                        state.m_drag_origin_x = rwx;
                        state.m_drag_origin_y = rwy;
                        state.m_drag_start_root_x = rwx + frac_x * rww;
                        state.m_drag_start_root_y = rwy + frac_y * rhh;
                        if (std::getenv("BAMBOO_DRAG_TRACE")) {
                            std::fprintf(stderr, "[drag] manual restore from maximized\n");
                        }
                    } else {
                        // Absolute from the grab anchor, recomputed every
                        // poll. The old incremental form fed each step's
                        // delta back through the current window position, so
                        // every ignored/late step was lost for good and the
                        // cursor walked away from a stationary window.
                        const int target_x =
                            state.m_drag_origin_x + (int)std::lround(wanted_dx);
                        const int target_y =
                            state.m_drag_origin_y + (int)std::lround(wanted_dy);
                        if (target_x != wx_now || target_y != wy_now) {
                            glfwSetWindowPos(window, target_x, target_y);
                        }
                    }
                }
                state.m_drag_last_screen_x = root_x;
                state.m_drag_last_screen_y = root_y;
            }
        }
        if (state.m_window_resizing) {
            // Absolute root pointer, same reasoning as the drag poll above.
            // This also drives the manual geometry while the cursor is
            // outside the window, where cursor-pos callbacks never fire.
            double root_x = 0.0, root_y = 0.0;
            bool pressed = false;
            bool queried = false;
#if defined(__linux__)
            {
                int qx = 0, qy = 0;
                unsigned int qmask = 0;
                if (state.x11_pointer_at(qx, qy, qmask)) {
                    root_x = (double)qx;
                    root_y = (double)qy;
                    pressed = (qmask & 0x100u) != 0; // Button1Mask
                    queried = true;
                }
            }
#endif
            if (!queried) {
                int wx0 = 0, wy0 = 0;
                glfwGetWindowPos(window, &wx0, &wy0);
                double cx = 0.0, cy = 0.0;
                glfwGetCursorPos(window, &cx, &cy);
                root_x = (double)wx0 + cx;
                root_y = (double)wy0 + cy;
                pressed =
                    glfwGetMouseButton(window, GLFW_MOUSE_BUTTON_LEFT) == GLFW_PRESS;
            }
            if (!pressed) {
                state.m_window_resizing = false;
                state.m_window_resize_wm_active = false;
                state.m_window_resize_edges_active = 0;
                state.m_window_resize_edges = 0;
                state.m_pressed = false;
                update_cursor(state);
                state.m_needs_render = true;
            } else {
                int cur_x = 0, cur_y = 0, cur_w = 0, cur_h = 0;
                glfwGetWindowPos(window, &cur_x, &cur_y);
                glfwGetWindowSize(window, &cur_w, &cur_h);
                int new_x = 0, new_y = 0, new_w = 0, new_h = 0;
                state.window_resize_target(root_x, root_y, new_x, new_y, new_w, new_h);
                bool wm_handling = false;
                if (state.m_window_resize_wm_active) {
                    const double wanted =
                        std::abs(root_x - state.m_window_resize_start_cursor_x) +
                        std::abs(root_y - state.m_window_resize_start_cursor_y);
                    const double moved =
                        std::abs((double)cur_x - state.m_window_resize_start_x) +
                        std::abs((double)cur_y - state.m_window_resize_start_y) +
                        std::abs((double)cur_w - state.m_window_resize_start_w) +
                        std::abs((double)cur_h - state.m_window_resize_start_h);
                    const bool wm_ignored =
                        glfwGetTime() - state.m_window_resize_start_time > 0.08 &&
                        wanted > 24.0 && moved < 2.0;
                    wm_handling = !wm_ignored;
                    if (wm_ignored) {
                        state.m_window_resize_wm_active = false;
                        if (std::getenv("BAMBOO_DRAG_TRACE")) {
                            std::fprintf(stderr, "[drag] resize wm moveresize ignored -> manual fallback\n");
                        }
                    }
                }
                if (!wm_handling &&
                    (new_x != cur_x || new_y != cur_y || new_w != cur_w || new_h != cur_h)) {
                    glfwSetWindowPos(window, new_x, new_y);
                    glfwSetWindowSize(window, new_w, new_h);
                }
            }
        }
        // Commands from the inspector window: arm or leave the picker, select an
        // element the user clicked in the tree.
        if (devtools::detail::handle_commands()) state.m_dirty = true;
        // The inspector window can be closed from its own title bar. Nothing is
        // left to read the socket then, so the session ends here: picker off,
        // selection dropped, highlight gone — not an inspector that keeps
        // eating clicks from a window that no longer exists.
        if (devtools::window_closed()) {
            BAMBOO_INFO("devtools: inspector window closed, picking and selection cleared");
            devtools::close();
            state.m_dirty = true;
        }
        // Belt and braces: picking eats every click by design, so it must
        // never outlive the session that armed it, whatever killed the window.
        if (devtools::detail::picking() && !devtools::attached()) {
            devtools::detail::set_picking(false);
            state.m_dirty = true;
        }
        // Watches edits and swaps generations between frames, so the render
        // path never sees a half-loaded module. A swap also re-reads the window
        // and the theme the app asks for, which is what makes editing the app's
        // own main.cpp live.
        if (state.m_hot && state.m_hot->poll()) apply_module_appearance(state);
        // Animation JSONs are assets, not module code: they reload on their
        // own poll even when the app was not built with hot reload.
        // Asset/manifest watches are development aids. With no inspector and
        // no hot reload there is nothing to reload, so do not stat files at
        // idle; that showed up as background CPU jitter.
        if (devtools::attached() || state.m_hot) {
            if (state.anim().poll_assets()) state.m_dirty = true;
            if (state.m_manifests.poll()) state.m_dirty = true;
            bool gpu_assets_changed = false;
            gpu_assets_changed |= shadersurface::poll_assets();
            gpu_assets_changed |= effects::poll_assets();
            gpu_assets_changed |= scene3d::poll_assets();
            gpu_assets_changed |= canvas::poll_assets();
            if (gpu_assets_changed) state.m_dirty = true;
        }
        run_scheduled(state);
        // Paint transitions (hover) only need a repaint. State clips are
        // sampled by the component while it builds, so a playing one needs the
        // tree rebuilt to advance the thumb or tick to the next instant.
        state.anim().tick();
        if (state.anim().active() && state.anim().due() &&
            !(state.m_pressed && state.m_splitter_node != kInvalidNode)) {
            state.m_dirty = true;
        }
        // Paint transitions must keep running while a splitter is dragged; only
        // rebuilds are suppressed there, otherwise the press fade freezes mid
        // gesture and snaps after the release.
        advance_hover(state);
        // Off-screen motion players are intentionally not sampled; when a
        // scroll or layout repaint brings one into view, sample it on that
        // render frame instead of waiting for an unrelated animation deadline.
        advance_motion(state, state.m_needs_render && !state.m_motion_nodes.empty());
        advance_transitions(state);
        advance_flip(state);
        update_caret_blink(state);

        if (glfwGetTime() >= state.m_renderer.next_animation_time()) {
            state.m_needs_render = true;
        }

        if (state.m_resize) refresh_metrics(state);

        // Benchmark stress mode: rebuild every frame so the trace measures the
        // full build+layout+paint path under constant invalidation. Off unless
        // BAMBOO_STRESS_REPAINT is set (the bench runner sets it).
        {
            static const bool stress_rebuild =
                std::getenv("BAMBOO_STRESS_REPAINT") != nullptr;
            if (stress_rebuild && state.m_window_shown) state.m_dirty = true;
        }

        state.frame.set_update_mode(UpdateMode::None);
        process_pending_bindings(state);

        // While a scroll glide is running, pending rebuilds wait until it
        // settles unless a virtualized viewport needs a fresh row window.
        // Streaming/animation repaint requests can arrive every frame; letting
        // them preempt scrolling would starve the wheel UI-side.
        const bool scrolling_now =
            state.m_scroll_active || state.m_autoscroll_active;
        const bool rebuild_now =
            state.m_dirty && !(scrolling_now && !state.m_scroll_window_changed);
        if (rebuild_now) {
            const bool first_frame = !state.m_window_shown;
            const auto rebuild_begin = std::chrono::steady_clock::now();

            // Node ids are recreated by every build; re-resolve hover after layout.
            state.m_hover_node = kInvalidNode;
            state.m_hover_leave_node = kInvalidNode;
            state.m_scrollbar_hover_node = kInvalidNode;
            state.m_scrollbar_x_hover_node = kInvalidNode;
            state.m_scroll_container_hover_node = kInvalidNode;
            // Instance identity for clips is "what asked, in which order", so
            // the counters start over with the tree. The paint-only hook is
            // per build: a view that stops registering it must not keep a
            // stale callback alive across rebuilds.
            state.m_paint_update = nullptr;
            state.m_has_explicit_damage = false;
            state.m_explicit_damage_full = false;
            state.m_explicit_damage.clear();
            state.m_binding_layout_repaint = false;
            state.anim().begin_build();
            if (state.frame.has_layout_transition()) state.m_flip.capture(state.frame);
            state.frame.begin(state.m_logical_w, state.m_logical_h, ++state.m_generation);
            state.m_css_bases.clear();

            const auto build_begin = std::chrono::steady_clock::now();
            state.state().begin_read_tracking();
            Element root = state.m_hot ? state.m_hot->build(state, state.m_build)
                                       : state.m_build(state);
            if (first_frame) {
                state.m_startup.build = elapsed_ms(build_begin);
                state.m_startup.marks.build = since_process_start();
            }
            if (!first_frame) bench::counters().build_ms += elapsed_ms(build_begin);
            if (!root.valid()) root = div().size_full();

            // The builder returns a detached subtree; attach it to the frame
            // root so traversal, hit-testing and painting all share one origin.
            state.frame.append(state.frame.root(), root.id());

            // Overlays are siblings of the user root, so their coordinates are
            // window-space and they paint/hit-test above the whole UI.
            if (state.m_overlay.visible) {
                Element overlay = state.m_components.create(
                    state.m_overlay.component, state, state.m_overlay.props);
                if (overlay.valid()) {
                    overlay.absolute().left(state.m_overlay.x).top(state.m_overlay.y);
                    // The top paint layer, so overlays cover base glyphs too.
                    overlay.index(kOverlayIndex);
                    state.frame.append(state.frame.root(), overlay.id());
                }
            }

            // A failed rebuild keeps the last good tree on screen and puts the
            // compiler output above it. The panel is built from core primitives
            // only, because components and the view are the code under repair.
            if (state.m_hot && state.m_hot->error_visible()) {
                Element panel = state.m_hot->error_view(state);
                if (panel.valid()) state.frame.append(state.frame.root(), panel.id());
            }

            // The picker's outline is chrome, not app content: it is appended
            // before layout so it is measured like any other node, and marked so
            // input and the published snapshot both ignore it.
            devtools::detail::chrome(state.frame);
            state.state().end_read_tracking();

            // User-resized boxes are applied before measurement so layout and
            // hit-testing use the persisted dimensions from this frame onward.
            // The first frame has no persisted values, so skip the full walk.
            if (!state.m_resizes.empty()) apply_resize_sizes(state, state.frame.root());
            apply_splitter_sizes(state, state.frame.root());

            // Offsets are keyed by a stable scroll path, so a rebuild after a
            // wheel event keeps the viewport where the user left it. One reused
            // buffer keeps the walk allocation-free.
            if (!state.m_scroll_offsets.empty() || !state.m_scroll_offsets_x.empty()) {
                std::string scroll_path = "scroll";
                apply_scroll_offsets(state, state.frame.root(), scroll_path);
            }

            // Apply the core-owned edit buffer before measuring/painting.
            sync_editable(state, state.frame.root());
            apply_focus_request(state);
            apply_surface_focus_request(state);
            sync_surface_focus(state);
            sync_pointer_surface(state);
            sync_drag_node(state);

            rebuild_key_index(state);
            // Resolve inherited font/size/color first so text bindings and the
            // retained scene see the current values, then install/apply the
            // live bindings (style + text before layout; bounds after layout).
            apply_transitions_after_build(state);
            layout::resolve_inheritance(state.frame, state.frame.root());
            state.m_bindings.install(state.frame);
            if (!state.m_bindings.empty()) {
                state.m_bindings.apply_all(state.frame, false, false);
                layout::resolve_inheritance(state.frame, state.frame.root());
            }
            const auto layout_begin = std::chrono::steady_clock::now();
            const retained::LayoutContext retained_ctx = make_retained_context(state);
            retained::Analysis retained_analysis =
                state.m_retained.analyze(state.frame, state.frame.root(), retained_ctx);
            static const bool layout_reuse_env = [] {
                const char* e = std::getenv("BAMBOO_LAYOUT_REUSE");
                return !e || std::atoi(e) != 0;
            }();
            if (!layout_reuse_env) retained_analysis.mode = retained::LayoutMode::Full;
            {
                UpdateMode mode = UpdateMode::Global;
                if (retained_analysis.change == retained::ChangeClass::Global) {
                    mode = UpdateMode::Global;
                } else if (retained_analysis.change == retained::ChangeClass::Structural) {
                    mode = UpdateMode::Structural;
                } else if (retained_analysis.mode == retained::LayoutMode::Incremental) {
                    mode = UpdateMode::LayoutIncremental;
                } else if (retained_analysis.mode == retained::LayoutMode::Skip) {
                    mode = UpdateMode::PaintBindings;
                }
                state.frame.set_update_mode(mode);
            }
            bool full_layout_done = false;
            if (retained_analysis.mode == retained::LayoutMode::Full) {
                layout::compute(state.frame, state.frame.root(), state.m_logical_w,
                                state.m_logical_h, state.m_scale);
                full_layout_done = true;
            } else if (retained_analysis.mode == retained::LayoutMode::Incremental) {
                bool ok = true;
                for (const NodeId relayout_root : retained_analysis.relayout_roots) {
                    if (!layout::relayout_subtree(state.frame, relayout_root, state.m_scale)) {
                        ok = false;
                        break;
                    }
                }
                if (ok) {
                    layout::run_layout_hooks(state.frame, state.frame.root());
                } else {
                    layout::compute(state.frame, state.frame.root(), state.m_logical_w,
                                    state.m_logical_h, state.m_scale);
                    full_layout_done = true;
                }
            } else {
                layout::run_layout_hooks(state.frame, state.frame.root());
            }
            (void)full_layout_done;
            if (ensure_caret_visible(state, state.frame.root())) {
                layout::compute(state.frame, state.frame.root(), state.m_logical_w,
                                state.m_logical_h, state.m_scale);
            }
            if (!state.m_scroll_bottom_requests.empty()) {
                for (const std::string& key : state.m_scroll_bottom_requests) {
                    for (NodeId id = 0; id < NodeId(state.frame.node_count()); ++id) {
                        Node& node = state.frame.node(id);
                        if (!node.style.scroll.enabled || node.scroll_key != key) continue;
                        layout::set_scroll_offset(state.frame, id, node.scroll_max,
                                                  node.scroll_offset_x);
                        node.scroll_target = node.scroll_offset;
                        node.scroll_target_x = node.scroll_offset_x;
                        node.scroll_animating = false;
                        node.scroll_animating_x = false;
                        state.m_scroll_offsets[key] = node.scroll_offset;
                        state.m_scroll_targets[key] = node.scroll_offset;
                        state.m_scroll_offsets_x[key] = node.scroll_offset_x;
                        state.m_scroll_targets_x[key] = node.scroll_offset_x;
                        break;
                    }
                }
                state.m_scroll_bottom_requests.clear();
            }
            if (!state.m_bindings.empty()) {
                // Bounds bindings run against the freshly laid-out boxes; a
                // paint-only style/text binding re-evaluates to the same value.
                state.m_bindings.apply_all(state.frame, true, false);
            }
            state.m_retained.finalize(state.frame, state.frame.root(), retained_ctx);
            collect_motion_nodes(state);
            if (state.frame.has_layout_motion()) advance_motion(state, true);
            state.m_motion_force = true;
            state.anim().request_sample();
            if (state.frame.has_layout_transition()) {
                if (state.m_flip.start(state.frame, state.anim().now() * 1000.0) > 0)
                    state.anim().wake_now();
                advance_flip(state);
            }
            if (first_frame) {
                state.m_startup.layout = elapsed_ms(layout_begin);
                state.m_startup.marks.layout = since_process_start();
            }
            if (!first_frame) bench::counters().layout_ms += elapsed_ms(layout_begin);
            static const bool rebuild_trace =
                std::getenv("BAMBOO_REBUILD_TRACE") != nullptr;
            if (rebuild_trace) {
                const auto now = std::chrono::steady_clock::now();
                const auto ms = [](auto a, auto b) {
                    return std::chrono::duration<double, std::milli>(b - a).count();
                };
                const char* mode = retained_analysis.mode == retained::LayoutMode::Skip
                                       ? "skip"
                                       : (retained_analysis.mode == retained::LayoutMode::Incremental
                                              ? "incremental"
                                              : "full");
                const char* cls = retained_analysis.change == retained::ChangeClass::Global
                                      ? "global"
                                      : (retained_analysis.change == retained::ChangeClass::Structural
                                             ? "structural"
                                             : (retained_analysis.change == retained::ChangeClass::Layout
                                                    ? "layout"
                                                    : "paint"));
                std::fprintf(stderr,
                             "[rebuild] gen=%u nodes=%u build=%.2fms layout=%.2fms scroll=%d mode=%s class=%s roots=%zu dirty=%zu\n",
                             state.m_generation, unsigned(state.frame.node_count()),
                             ms(rebuild_begin, layout_begin), ms(layout_begin, now),
                             int(scrolling_now), mode, cls,
                             retained_analysis.relayout_roots.size(),
                             retained_analysis.layout_dirty);
            }

            if (!scrolling_now) {
                state.m_needs_render = false;
                run_paint_update(state, false);
            }

            // Resolve what the pointer is over against the tree that was just
            // laid out, then hand that same tree to the inspector.
            const bool inspector_moved =
                devtools::detail::track(state.frame, state.m_mouse_x, state.m_mouse_y,
                                        state.m_pointer_inside);
            devtools::publish(state.frame, options.title, state.m_scale);

            // CPU-first first frame: rasterize the steady rect+text scene and
            // map the X11 window with it while the GPU worker finishes. The
            // window is never mapped empty, and the GPU handover replaces the
            // CPU pixmap once the real WebGPU frame has been presented.
            bool cpu_shown_early = false;
            const bool cpu_first_enabled = [] {
                const char* e = std::getenv("BAMBOO_CPU_FIRST");
                return !e || std::atoi(e) != 0;
            }();
            if (first_frame && cpu_first_enabled && !state.m_wayland) {
#if defined(__linux__)
                if (state.m_x11_display && state.m_x11_window) {
                    const auto cpu_begin = std::chrono::steady_clock::now();
                    render::Renderer cpu_renderer;
                    render::Renderer::SoftwareFrame cpu_frame;
                    const bool cpu_ok = cpu_renderer.render_software(
                        state.frame, Theme::current(), state.m_scale, glfwGetTime(),
                        cpu_frame);
                    if (cpu_ok) {
                        const auto cpu_present_begin = std::chrono::steady_clock::now();
                        uint64_t pixmap = 0;
                        const bool installed =
                            platform::linux_x11::install_background_image_rgba(
                                state.m_x11_display, state.m_x11_window, cpu_frame.width,
                                cpu_frame.height, cpu_frame.rgba.data(),
                                cpu_frame.width * 4, &pixmap);
                        if (installed) {
                            state.m_cpu_bg_pixmap = pixmap;
                            state.m_startup.cpu_first_used = true;
                            state.m_startup.cpu_paint = cpu_frame.paint_ms;
                            state.m_startup.cpu_raster = cpu_frame.raster_ms;
                            state.m_startup.cpu_present =
                                elapsed_ms(cpu_present_begin);
                            state.m_startup.cpu_first = elapsed_ms(cpu_begin);
                            const auto show_begin = std::chrono::steady_clock::now();
                            state.m_startup.marks.show_begin = since_process_start();
                            glfwShowWindow(window);
                            state.m_startup.show = elapsed_ms(show_begin);
                            state.m_startup.marks.show_end = since_process_start();
                            cpu_shown_early = true;
                        } else {
                            BAMBOO_WARN("CPU first frame: X11 present failed; using GPU-only show");
                        }
                    }
                    if (std::getenv("BAMBOO_STARTUP_TRACE")) {
                        BAMBOO_INFO("Startup: cpu_first ok=%d total=%.2f paint=%.2f raster=%.2f present=%.2f",
                                    int(cpu_shown_early), elapsed_ms(cpu_begin),
                                    cpu_frame.paint_ms, cpu_frame.raster_ms,
                                    state.m_startup.cpu_present);
                    }
                }
#elif defined(_WIN32)
                if (state.m_win32_window_shown) {
                    const auto cpu_begin = std::chrono::steady_clock::now();
                    render::Renderer cpu_renderer;
                    render::Renderer::SoftwareFrame cpu_frame;
                    const bool cpu_ok = cpu_renderer.render_software(
                        state.frame, Theme::current(), state.m_scale, glfwGetTime(),
                        cpu_frame);
                    if (cpu_ok) {
                        HWND hwnd = glfwGetWin32Window(window);
                        const auto cpu_present_begin = std::chrono::steady_clock::now();
                        if (hwnd &&
                            platform::win32::present_rgba_window(
                                hwnd, cpu_frame.width, cpu_frame.height,
                                cpu_frame.rgba.data(), cpu_frame.width * 4)) {
                            state.m_startup.cpu_first_used = true;
                            state.m_startup.cpu_paint = cpu_frame.paint_ms;
                            state.m_startup.cpu_raster = cpu_frame.raster_ms;
                            state.m_startup.cpu_present = elapsed_ms(cpu_present_begin);
                            state.m_startup.cpu_first = elapsed_ms(cpu_begin);
                            // Real CPU scene pixels are in the cloaked window
                            // surface: uncloak now rather than showing blank.
                            reveal_win32_window();
                            cpu_shown_early = true;
                        } else {
                            BAMBOO_WARN("CPU first frame: Win32 DIB present failed; keeping cloak until GPU frame");
                        }
                    }
                    if (std::getenv("BAMBOO_STARTUP_TRACE")) {
                        BAMBOO_INFO("Startup: cpu_first ok=%d total=%.2f paint=%.2f raster=%.2f present=%.2f",
                                    int(cpu_shown_early), elapsed_ms(cpu_begin),
                                    cpu_frame.paint_ms, cpu_frame.raster_ms,
                                    state.m_startup.cpu_present);
                    }
                }
#endif
            }

            const auto gpu_begin = std::chrono::steady_clock::now();
            if (first_frame) state.m_startup.marks.gpu_wait_begin = since_process_start();
            if (!gpu_ready) {
#if defined(__APPLE__)
                // The device worker was joined before surface/renderer init.
#else
                // Join first: renderer.init() initializes the image cache,
                // and prefetch() must not read its limits concurrently.
                gpu_worker.join();
#endif
                state.m_renderer.prefetch_images(state.frame);
                if (!gpu_init_ready) {
                    BAMBOO_ERROR("WebGPU: context/renderer init failed");
                    state.m_gpu.shutdown();
                    glfwDestroyWindow(window);
                    glfwTerminate();
                    return 1;
                }
                // The worker configured the surface with the framebuffer size
                // captured at window creation; keep that size in sync.
                state.m_fb_w = native.width;
                state.m_fb_h = native.height;
                gpu_ready = true;
            }
            if (first_frame) {
                state.m_startup.gpu = elapsed_ms(gpu_begin);
                state.m_startup.gpu_wait = state.m_startup.gpu;
                state.m_startup.marks.gpu_wait_end = since_process_start();
            }

            // No offsets or pointer on the first frame: both functions walk the
            // whole tree for nothing while the window is still hidden.
            if (!first_frame) {
                store_scroll_offsets(state, state.frame.root());
                update_hover(state);
                update_cursor(state);
            }

            const auto draw_begin = std::chrono::steady_clock::now();
            if (first_frame) state.m_startup.marks.draw_begin = since_process_start();
            // A virtualized window that changed mid-glide rebuilds inside the
            // frame interval; the smooth-scroll branch below draws on the
            // display cadence. Presenting this partial rebuild as well put two
            // frames a couple of milliseconds apart and broke the glide pacing.
            if (!scrolling_now) {
                draw_frame(state);
            } else {
                state.m_needs_render = false;
            }
            if (first_frame) {
                state.m_startup.draw = elapsed_ms(draw_begin);
                state.m_startup.present = state.m_last_present_ms;
                state.m_startup.marks.draw_end = since_process_start();
                state.m_startup.marks.present = since_process_start();
            }
            // The first frame built by the new generation is on screen, so the
            // previous module can be unmapped and its staged copy deleted.
            if (state.m_hot) state.m_hot->commit();
            state.m_dirty = false;
            state.m_scroll_window_changed = false;
            state.m_reflow = false;
            // Layout/rects may have moved the caret: refresh IME context.
            state.m_ime_context_dirty = true;
            ime_update_context(state);
            // Moving the highlight rebuilds the chrome, so it needs another
            // pass rather than just another paint.
            if (inspector_moved) state.m_dirty = true;

            if (first_frame) {
#if defined(_WIN32)
                if (state.m_win32_cloaked) {
                    // Wait until the first WebGPU frame is actually done on
                    // the GPU and composed by DWM before removing the cloak.
                    state.m_gpu.wait_presented();
                    reveal_win32_window();
                }
#endif
#if defined(_WIN32)
                const bool window_pre_shown = state.m_win32_window_shown;
#else
                const bool window_pre_shown = false;
#endif
                if (!cpu_shown_early && !window_pre_shown) {
                    const auto show_begin = std::chrono::steady_clock::now();
                    state.m_startup.marks.show_begin = since_process_start();
                    if (!state.m_wayland) glfwShowWindow(window);
                    state.m_startup.show = elapsed_ms(show_begin);
                    state.m_startup.marks.show_end = since_process_start();
                }
                state.m_window_shown = true;
                state.m_startup.marks.after_present = since_process_start();
#if defined(__APPLE__)
                if (std::getenv("BAMBOO_MACOS_WINDOW_SMOKE")) {
                    glfwSetWindowShouldClose(window, GLFW_TRUE);
                }
#endif
                const auto& p = state.m_startup;
                BAMBOO_INFO("Startup: %.1f ms (total %.1f) · glfw %.1f · text %.1f · components %.1f · build %.1f · layout %.1f · gpu %.1f (device %.1f ∥ surface %.1f · pipelines %.1f) · draw %.1f · present %.1f · gpu_wait %.1f · ime %.1f · show %.1f · cpu_first %.1f (paint %.1f raster %.1f present %.1f)",
                            startup_ms(), elapsed_ms(g_process_start), p.glfw, p.text,
                            p.components, p.build, p.layout, p.gpu, p.gpu_device,
                            p.surface, p.renderer, p.draw, p.present, p.gpu_wait,
                            p.ime, p.show, p.cpu_first, p.cpu_paint, p.cpu_raster,
                            p.cpu_present);
                if (std::getenv("BAMBOO_STARTUP_TRACE")) {
                    const auto& m = p.marks;
                    BAMBOO_INFO("Startup: marks entry=%.2f worker_start=%.2f glfw_init=%.2f window_created=%.2f text=%.2f components=%.2f ime_start_begin=%.2f ime_start_end=%.2f build=%.2f layout=%.2f gpu_wait_begin=%.2f gpu_wait_end=%.2f draw_begin=%.2f draw_end=%.2f present=%.2f show_begin=%.2f show_end=%.2f after_present=%.2f",
                                m.entry, m.worker_start, m.glfw_init, m.window_created,
                                m.text, m.components, m.ime_start_begin,
                                m.ime_start_end, m.build, m.layout, m.gpu_wait_begin,
                                m.gpu_wait_end, m.draw_begin, m.draw_end, m.present,
                                m.show_begin, m.show_end, m.after_present);
                }

                bench::Snapshot snap;
                snap.total_ms = startup_ms();
                snap.glfw_ms = p.glfw;
                snap.text_ms = p.text;
                snap.components_ms = p.components;
                snap.build_ms = p.build;
                snap.layout_ms = p.layout;
                snap.gpu_ms = p.gpu;
                snap.device_ms = p.gpu_device;
                snap.surface_ms = p.surface;
                snap.pipelines_ms = p.renderer;
                snap.draw_ms = p.draw;
                snap.gpu_wait_ms = p.gpu_wait;
                snap.ime_ms = p.ime;
                snap.show_ms = p.show;
                snap.after_present_ms = p.marks.after_present;
                snap.entry_ms = p.marks.entry;
                snap.worker_start_ms = p.marks.worker_start;
                snap.glfw_init_ms = p.marks.glfw_init;
                snap.window_created_ms = p.marks.window_created;
                snap.build_end_ms = p.marks.build;
                snap.layout_end_ms = p.marks.layout;
                snap.gpu_wait_begin_ms = p.marks.gpu_wait_begin;
                snap.gpu_wait_end_ms = p.marks.gpu_wait_end;
                snap.draw_begin_ms = p.marks.draw_begin;
                snap.draw_end_ms = p.marks.draw_end;
                snap.present_end_ms = p.marks.present;
                snap.show_begin_ms = p.marks.show_begin;
                snap.show_end_ms = p.marks.show_end;
                snap.ime_start_begin_ms = p.marks.ime_start_begin;
                snap.ime_start_end_ms = p.marks.ime_start_end;
                snap.cpu_ms = bench::process_cpu_ms();
                const auto& c = bench::counters();
                snap.draw_calls = c.draw_calls;
                snap.rects = c.rects;
                snap.glyphs = c.glyphs;
                snap.images = c.images;
                snap.gpu_bytes_uploaded = c.gpu_bytes_uploaded;
                snap.gpu_textures = c.gpu_textures;
                snap.gpu_buffers = c.gpu_buffers;
                snap.gpu_pipelines = c.gpu_pipelines;
                snap.gpu_shader_modules = c.gpu_shader_modules;
                snap.baked_glyph_hits = c.baked_glyph_hits;
                snap.paint_ms = c.paint_ms;
                snap.upload_ms = c.upload_ms;
                snap.present_ms = c.present_ms;
                snap.nodes = state.frame.node_count();
                snap.peak_rss_kb = bench::peak_rss_kb();
                bench::report(snap);
                // App loaded and first frame presented: parse the remaining
                // manifests now, in the next idle iteration, so the analysis
                // cost stays off the startup path (builders stay lazy).
                state.schedule_after(0.0f, [&state]() {
                    state.m_components.preload_parsed();
                });
                // Release the CPU first-frame pixmap after the GPU frame has
                // had time to present, so steady-state memory is unaffected.
                if (state.m_startup.cpu_first_used && state.m_cpu_bg_pixmap) {
                    state.schedule_after(0.25f, [&state]() {
                        if (state.m_cpu_bg_pixmap) {
#if defined(__linux__)
                            platform::linux_x11::release_background_image(
                                state.m_x11_display, state.m_x11_window,
                                state.m_cpu_bg_pixmap);
#endif
                            state.m_cpu_bg_pixmap = 0;
                        }
                    });
                }
            }
        } else if (scrolling_now) {
            state.m_has_explicit_damage = false;
            state.m_explicit_damage.clear();
            state.m_explicit_damage_full = false;
            // Smooth scroll: ease the target, shift the rects that already
            // exist and repaint. A wheel gesture never rebuilds, measures or
            // arranges the tree.
            const double frame_interval =
                std::max(1.0 / 240.0, state.m_refresh_interval);
            double now = glfwGetTime();
            if (state.m_scroll_next_time <= 0.0) {
                // Idle -> scrolling: take the first step now (nominal dt) so
                // the gesture answers immediately, then lock to display rate.
                state.m_scroll_last_time = now - frame_interval;
                state.m_scroll_next_time = now;
            }
            // One step per display refresh. Keep waiting until the deadline
            // even when input/timer events wake the wait early, and never let
            // a callback reset the animation clock: an early 1 ms frame plus
            // the following late one is exactly the wheel-notch hitch.
            bool interrupted = false;
            while (true) {
                now = glfwGetTime();
                if (now >= state.m_scroll_next_time) break;
                glfwWaitEventsTimeout(state.m_scroll_next_time - now);
                if (glfwWindowShouldClose(window)) {
                    interrupted = true;
                    break;
                }
                if (state.m_dirty && state.m_scroll_window_changed) {
                    // A virtualized viewport left the window it was built
                    // around: rebuild before advancing the glide. Other dirty
                    // sources stay deferred until the glide settles.
                    interrupted = true;
                    break;
                }
            }
            if (interrupted) continue;
            now = glfwGetTime();
            const double due = now - state.m_scroll_last_time;
            // Nominal display interval keeps every eased step visually even
            // despite sleep/draw jitter. Only a genuinely dropped frame
            // (more than one interval late) catches up with real elapsed time.
            float dt = float(frame_interval);
            if (due > frame_interval * 1.6 || due < frame_interval * 0.5) {
                dt = float(std::clamp(due, 0.001, 0.05));
            }
            state.m_scroll_last_time = now;
            state.m_scroll_next_time += frame_interval;
            if (state.m_scroll_next_time <= now) {
                state.m_scroll_next_time = now + frame_interval;
            }
            apply_autoscroll(state, dt);
            const bool still = layout::step_scroll(state.frame, dt);
            // Content glides under the pointer: keep hover and the scrollbar
            // reveal aligned with the rows that are actually there.
            update_hover(state);
            if (std::getenv("BAMBOO_SCROLL_TRACE")) {
                for (NodeId id = 0; id < state.frame.node_count(); ++id) {
                    const Node& n = state.frame.node(id);
                    if (!n.style.scroll.enabled ||
                        (!n.scroll_animating && !n.scroll_animating_x)) {
                        continue;
                    }
                    std::fprintf(stderr,
                                 "[smooth] dt=%.1f id=%u offset=%.2f target=%.2f max=%.1f\n",
                                 dt * 1000.0f, id, n.scroll_offset, n.scroll_target,
                                 n.scroll_max);
                }
                if (!still) std::fputs("[smooth] settled\n", stderr);
            }
            store_scroll_offsets(state, state.frame.root());
            // A virtualized list only rebuilds its window on wheel events;
            // during a long glide the offset can travel past the built
            // window into blank spacer content (scroll looks stuck).
            // Rebuild around the current offset once it leaves the span.
            for (NodeId id = 0; id < state.frame.node_count(); ++id) {
                const Node& n = state.frame.node(id);
                if (!n.virtualized || n.virtual_row_height <= 0.0f ||
                    n.scroll_key.empty()) {
                    continue;
                }
                const float& built = state.m_virtual_built[n.scroll_key];
                if (std::abs(n.scroll_offset - built) >
                    n.virtual_row_height *
                    (n.virtual_overscan_rows > 0.0f ? n.virtual_overscan_rows : 12.0f)) {
                    state.m_dirty = true;
                    state.m_scroll_window_changed = true;
                    break;
                }
            }
            if (devtools::detail::track(state.frame, state.m_mouse_x, state.m_mouse_y,
                                        state.m_pointer_inside)) {
                state.m_dirty = true;
            }
            state.m_needs_render = false;
            state.frame.set_update_mode(UpdateMode::PaintBindings);
            run_paint_update(state);
            devtools::publish(state.frame, options.title, state.m_scale);
            const auto draw_begin = std::chrono::steady_clock::now();
            const auto before = bench::counters();
            draw_frame(state);
            if (std::getenv("BAMBOO_SCROLL_TRACE")) {
                const auto after = bench::counters();
                const double draw_ms =
                    std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - draw_begin)
                        .count();
                std::fprintf(stderr,
                             "[frame] draw=%.1f paint=%.1f blur=%.1f passes=%llu "
                             "draws=%llu\n",
                             draw_ms, after.paint_ms - before.paint_ms,
                             after.blur_ms - before.blur_ms,
                             static_cast<unsigned long long>(after.blur_passes -
                                                             before.blur_passes),
                             static_cast<unsigned long long>(after.draw_calls -
                                                             before.draw_calls));
            }
            state.m_reflow = false;
            state.m_scroll_active = still;
            if (!still && !state.m_autoscroll_active) {
                state.m_scroll_last_time = 0.0;
                state.m_scroll_next_time = 0.0;
            }
        } else if (state.m_reflow) {
            // Live splitter/resize gesture: reuse the existing component tree.
            const auto reflow_begin = std::chrono::steady_clock::now();
            layout::compute(state.frame, state.frame.root(), state.m_logical_w,
                            state.m_logical_h, state.m_scale);
            bench::counters().layout_ms += elapsed_ms(reflow_begin);
            if (!state.m_bindings.empty()) state.m_bindings.apply_all(state.frame, true, false);
            state.m_retained.finalize(state.frame, state.frame.root(),
                                      make_retained_context(state));
            state.m_needs_render = false;
            state.m_has_explicit_damage = false;
            state.m_explicit_damage.clear();
            state.frame.set_update_mode(UpdateMode::Global);
            run_paint_update(state, false);
            if (devtools::detail::track(state.frame, state.m_mouse_x, state.m_mouse_y,
                                        state.m_pointer_inside)) {
                state.m_dirty = true;
            }
            devtools::publish(state.frame, options.title, state.m_scale);
            draw_frame(state);
            state.m_reflow = false;
        } else if (state.m_needs_render) {
            // Selection, caret, motion and retained binding updates change
            // pixels only (or run layout in place when a binding asks for it):
            // re-render the existing laid-out frame instead of rebuilding.
            state.m_needs_render = false;
            if (state.frame.update_mode() == UpdateMode::None) {
                state.frame.set_update_mode(UpdateMode::PaintBindings);
            }
            run_paint_update(state);
            render::Renderer::DamageHint hint;
            const render::Renderer::DamageHint* hint_ptr = nullptr;
            if (state.m_has_explicit_damage) {
                hint.full = state.m_explicit_damage_full;
                hint.rects = std::move(state.m_explicit_damage);
                state.m_explicit_damage.clear();
                state.m_has_explicit_damage = false;
                state.m_explicit_damage_full = false;
                hint_ptr = &hint;
            }
            if (state.m_binding_layout_repaint) {
                state.m_binding_layout_repaint = false;
                update_hover(state);
                update_cursor(state);
                devtools::publish(state.frame, options.title, state.m_scale);
            }
            const bool allow_partial =
                hint_ptr ? true : (state.m_paint_update == nullptr);
            draw_frame(state, allow_partial, hint_ptr);
        } else {
            // During an active splitter drag, render at full rate for
            // immediate cursor tracking.
            if (state.m_pressed && state.m_splitter_node != kInvalidNode) {
                glfwPollEvents();
                continue;
            }
            // Event-driven: no frames while nothing changes. While an input or
            // focusable surface owns the keyboard, wake at the next caret
            // toggle instead of polling.
            double timeout = 0.15;
            if (!state.m_focused_edit.empty() ||
                state.m_focused_surface != kInvalidNode) {
                const double phase =
                    std::fmod(glfwGetTime() - state.m_caret_blink_start, 1.0);
                timeout = std::max(0.01, phase < 0.5 ? 0.5 - phase : 1.0 - phase);
            }
            const double next_animation = state.m_renderer.next_animation_time();
            if (std::isfinite(next_animation)) {
                timeout = std::min(timeout,
                                   std::max(0.0, next_animation - glfwGetTime()));
            }
            const double next_clip = state.anim().next_wake();
            if (next_clip > 0.0) {
                timeout = std::min(timeout,
                                   std::max(0.0, next_clip - state.anim().now()));
            }
            if (state.m_transitions.any_active() || state.m_flip.active_count() > 0) {
                constexpr double kPaintFrame = 1.0 / 60.0;
                timeout = std::min(timeout, kPaintFrame);
            }
            const double next_scheduled = next_scheduled_deadline(state);
            if (std::isfinite(next_scheduled)) {
                timeout = std::min(timeout,
                                   std::max(0.0, next_scheduled - glfwGetTime()));
            }
            // With reloading active the idle wake-up doubles as the watcher
            // tick, so a save is noticed within one poll interval.
            if (state.m_hot) timeout = std::min(timeout, state.m_hot->poll_seconds());
            // An open inspector can send a command at any time; without this the
            // idle wake-up would delay it by the whole idle interval.
            if (devtools::attached()) timeout = std::min(timeout, 0.03);
            // A window drag polls the absolute pointer (and, under a WM grab,
            // may receive no client events at all): wake at pointer rate
            // instead of the 150 ms idle cadence so it cannot lag behind.
            if (state.m_dragging || state.m_window_resizing)
                timeout = std::min(timeout, 0.008);
            // Animation/scheduled-frame deadlines are often a single display
            // interval away, and an OS wait that returns 0.4 ms late turns a
            // requested 60 Hz cadence into ~58.5 fps. Wake early by the delay
            // measured on this machine: if nothing happened the next loop
            // iterations consume the tiny remainder; if input arrived it is
            // processed immediately.
            if (g_external_dawn_wake.exchange(false, std::memory_order_acq_rel)) {
                state.m_needs_render = true;
                continue;
            }
            const double wait_timeout = wait_pacer.wait_for(timeout);
            const double wait_begin = glfwGetTime();
            glfwWaitEventsTimeout(wait_timeout);
            wait_pacer.observe(wait_timeout, glfwGetTime() - wait_begin);
            if (g_external_dawn_wake.exchange(false, std::memory_order_acq_rel)) {
                state.m_needs_render = true;
            }
        }
    }

    // Release everything that points into module code before it is unmapped.
#if defined(__linux__)
    if (state.m_cpu_bg_pixmap) {
        platform::linux_x11::release_background_image(
            state.m_x11_display, state.m_x11_window, state.m_cpu_bg_pixmap);
        state.m_cpu_bg_pixmap = 0;
    }
#endif
    state.m_ime.stop();
    if (state.m_hot) {
        detach_module_state(state);
        state.m_hot.reset();
    }
    devtools::close();
    SignalHook::install({});
    SignalHook::install_source({});
    detail::set_frame(nullptr);
    detail::set_drag_session(nullptr);
    if (state.m_hand_cursor) glfwDestroyCursor(state.m_hand_cursor);
    if (state.m_ibeam_cursor) glfwDestroyCursor(state.m_ibeam_cursor);
    if (state.m_resize_h_cursor) glfwDestroyCursor(state.m_resize_h_cursor);
    if (state.m_resize_v_cursor) glfwDestroyCursor(state.m_resize_v_cursor);
    if (state.m_crosshair_cursor) glfwDestroyCursor(state.m_crosshair_cursor);
    // Notify every external Dawn surface painted since startup (including ones
    // later detached from the UI tree) before tearing down the shared device.
    state.m_renderer.notify_external_dawn_shutdown();
    // Dawn surface/device and the borrowed Cocoa layer must be torn down while
    // the GLFW NSView still exists.
    state.m_gpu.shutdown();
    glfwDestroyWindow(window);
    glfwTerminate();
    return 0;
}

bool App::install_desktop_integration(const desktop::AppIdentity& identity,
                                      std::string* error) {
    const desktop::DesktopInstallResult result =
        desktop::install_desktop_integration(identity);
    if (!result.ok) {
        if (error) *error = result.message;
        return false;
    }
    return true;
}

bool App::remove_desktop_integration(std::string_view app_id, std::string* error) {
    const desktop::DesktopInstallResult result =
        desktop::remove_desktop_integration(std::string(app_id));
    if (!result.ok) {
        if (error) *error = result.message;
        return false;
    }
    return true;
}

} // namespace bamboo
