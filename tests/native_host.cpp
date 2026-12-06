#include "core.hpp"
#include "preferences_writer.hpp"
#include "window.hpp"
#include "localization.hpp"
#include "engine_supervisor.hpp"

#include <XPLMDataAccess.h>
#include <XPLMDisplay.h>
#include <XPLMMenus.h>
#include <XPLMPanelGraphics.h>
#include <XPLMPlugin.h>
#include <XPLMProcessing.h>
#include <XPLMUtilities.h>
#include <imgui_internal.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>

#include <iostream>
#include <iterator>
#include <stdexcept>
#include <thread>

using namespace xsl;

static_assert(XSL_ABI_VERSION == 1u);

int locale_test_engine();

namespace {
struct Plugin {
    void* library = nullptr;
    int (*start)(char*, char*, char*) = nullptr;
    int (*enable)() = nullptr;
    void (*disable)() = nullptr;
    void (*stop)() = nullptr;
    void (*receive)(XPLMPluginID, int, void*) = nullptr;
    std::string path, title, signature;
    bool enabled = false;
    XPLMCreateWindow_t window{}, overlay{};
    XPLMMenuHandler_f menu = nullptr;
    void* menu_data = nullptr;
    XPLMFlightLoop_f flight = nullptr;
    void* flight_data = nullptr;
    XPLMCommandCallback_f command = nullptr;
    void* command_data = nullptr;
};
Plugin plugins[3];
struct RegisteredDataRef {
    XPLMGetDatai_f read;
    void* context;
};
std::map<std::string, RegisteredDataRef> datarefs;
std::string delivered_text, delivered_language;
uint64_t cancelled_session = 0;
unsigned rescheduled = 0, service_stopped = 0;
uint64_t captured_session = 0, delivered_session = 0;
int current = 0, drawn = 0;
int vertices = 0, mouse_x = 0, mouse_y = 0;
std::vector<std::pair<float, float>>* activity_card_bounds = nullptr;
struct DrawColorProbe {
    ImU32 color;
    bool matched = false;
    float top = 84.f, bottom = 111.f;
};
DrawColorProbe* draw_color_probe = nullptr;
XPLMWindowID keyboard_window = nullptr;
int settings_min_width = 0;
std::string prefs;
auto started = Clock::now();
XPLMLanguageCode language = xplm_Language_French;

struct AsPlugin {
    int previous;
    explicit AsPlugin(int id) : previous(current) { current = id; }
    ~AsPlugin() { current = previous; }
};

void require(bool condition, const char* hint) {
    if (!condition) throw std::runtime_error(hint);
}

template<class T>
void bind(Plugin& plug, T& callback, const char* name) {
    callback = reinterpret_cast<T>(dlsym(plug.library, name));
    require(callback != nullptr, name);
}

void load(int id, const char* binary, const fs::path& apparent) {
    auto& plug = plugins[id];
    plug.path = apparent.u8string();
    plug.library = dlopen(binary, RTLD_NOW | RTLD_LOCAL);
    if (!plug.library) throw std::runtime_error(dlerror());
    bind(plug, plug.start, "XPluginStart");
    bind(plug, plug.enable, "XPluginEnable");
    bind(plug, plug.disable, "XPluginDisable");
    bind(plug, plug.stop, "XPluginStop");
    bind(plug, plug.receive, "XPluginReceiveMessage");
    AsPlugin as(id);
    char title[256]{}, signature[256]{}, description[256]{};
    require(plug.start(title, signature, description) == 1, "start");
    plug.title = title;
    plug.signature = signature;
    plug.enabled = plug.enable() == 1;
    require(plug.enabled, "enable");
}

void draw(int id) {
    AsPlugin as(id);
    auto& plug = plugins[id];
    plug.menu(plug.menu_data, nullptr);
    require(plug.window.visible, "window visible after menu item");
    const int before = drawn;
    require(plug.window.contentType == xplm_WindowContentTypePanelGraphics, "panel graphics");
    plug.window.drawWindowFunc(reinterpret_cast<XPLMWindowID>(&plug.window), plug.window.refcon);
    require(drawn > before, "Dear ImGui emitted draw calls");
}

void click(int x, int y) {
    AsPlugin as(1);
    auto& window = plugins[1].window;
    const auto id = reinterpret_cast<XPLMWindowID>(&window);
    mouse_x = window.left + x;
    mouse_y = window.top - y;
    draw(1);
    window.handleMouseClickFunc(id, mouse_x, mouse_y, xplm_MouseDown, window.refcon);
    draw(1);
    window.handleMouseClickFunc(id, mouse_x, mouse_y, xplm_MouseUp, window.refcon);
    draw(1);
    mouse_x = mouse_y = 0;
}

void pump(int id) {
    AsPlugin as(id);
    auto& plug = plugins[id];
    plug.flight(0.01f, 0.01f, 0, plug.flight_data);
}

int read_dataref(const char* name) {
    const auto& ref = datarefs.at(name);
    return ref.read(ref.context);
}

void wait_for_engine(bool pump_diagnostic = false) {
    const auto limit = Clock::now() + 3s;
    do {
        pump(1);
        if (pump_diagnostic) pump(2);
        if (read_dataref(XSL_DATAREF_SERVICE_READY)) return;
        std::this_thread::sleep_for(10ms);
    } while (Clock::now() < limit);
    require(false, "engine became ready");
}

XslRequest provider_request(uint32_t operation = XSL_PTT_BEGIN, uint64_t session = 0, int sender = 2) {
    AsPlugin as(sender);
    XslRequest request{};
    request.version = XSL_ABI_VERSION;
    request.struct_size = sizeof(request);
    request.operation = operation;
    request.session = session;
    request.status = XSL_SERVICE_UNAVAILABLE;
    XPLMSendMessageToPlugin(1, XSL_MESSAGE_REQUEST, &request);
    return request;
}
} // namespace

XPLMPluginID XPLMGetMyID() { return current; }
void XPLMGetSystemPath(char* path) { std::strcpy(path, fs::path(prefs).parent_path().c_str()); }
int XPLMIsPluginEnabled(XPLMPluginID id) { return id > 0 && id < 3 && plugins[id].enabled; }
XPLMPluginID XPLMFindPluginBySignature(const char* signature) {
    for (int i = 1; i < 3; ++i) if (plugins[i].signature == signature) return i;
    return XPLM_NO_PLUGIN_ID;
}
void XPLMGetPluginInfo(XPLMPluginID id, char* name, char* path, char* sig, char* description) {
    const auto& plug = plugins[id];
    if (name) std::strcpy(name, plug.title.c_str());
    if (path) std::strcpy(path, plug.path.c_str());
    if (sig) std::strcpy(sig, plug.signature.c_str());
    if (description) *description = '\0';
}
void XPLMEnableFeature(const char*, int) {}
void XPLMSendMessageToPlugin(XPLMPluginID id, int message, void* parameter) {
    if (!XPLMIsPluginEnabled(id)) return;
    const int sender = current;
    if (id == 2 && sender == 1 && message == XSL_MESSAGE_EVENT) {
        const auto& event = *static_cast<const XslEvent*>(parameter);
        if (event.kind == XSL_CAPTURE_STARTED) captured_session = event.session;
        if (event.kind == XSL_SERVICE_STOPPED) ++service_stopped;
        if (event.kind == XSL_RESULT && event.status == XSL_CANCELLED) cancelled_session = event.session;
        if (event.kind == XSL_RESULT && event.status == XSL_OK) {
            delivered_session = event.session;
            delivered_text = event.text;
            delivered_language = event.language;
        }
    }
    AsPlugin as(id);
    plugins[id].receive(sender, message, parameter);
}
void XPLMGetPrefsPath(char* value) { std::strcpy(value, prefs.c_str()); }
void XPLMDebugString(const char*) {}
XPLMLanguageCode XPLMGetLanguage() { return language; }
void XPLMGetVersions(int* xplane, int* sdk, XPLMHostApplicationID* host) {
    *xplane = 12440;
    *sdk = 440;
    *host = xplm_Host_XPlane;
}
float XPLMGetElapsedTime() { return std::chrono::duration<float>(Clock::now() - started).count(); }

XPLMDataRef XPLMRegisterDataAccessor(const char* name, XPLMDataTypeID type, int writable,
    XPLMGetDatai_f read, XPLMSetDatai_f write_int, XPLMGetDataf_f read_float, XPLMSetDataf_f write_float,
    XPLMGetDatad_f read_double, XPLMSetDatad_f write_double, XPLMGetDatavi_f read_int_array,
    XPLMSetDatavi_f write_int_array, XPLMGetDatavf_f read_float_array, XPLMSetDatavf_f write_float_array,
    XPLMGetDatab_f read_bytes, XPLMSetDatab_f write_bytes, void* read_context, void* write_context) {
    require(current == 1 && type == xplmType_Int && !writable && read && !write_int &&
        !read_float && !write_float && !read_double && !write_double && !read_int_array && !write_int_array &&
        !read_float_array && !write_float_array && !read_bytes && !write_bytes && !write_context,
        "dataref is a read-only integer");
    auto inserted = datarefs.emplace(name, RegisteredDataRef{read, read_context});
    require(inserted.second, "unique dataref");
    return reinterpret_cast<XPLMDataRef>(&inserted.first->second);
}

void XPLMUnregisterDataAccessor(XPLMDataRef handle) {
    const auto ref = std::find_if(datarefs.begin(), datarefs.end(), [&](auto& entry) {
        return reinterpret_cast<XPLMDataRef>(&entry.second) == handle;
    });
    require(ref != datarefs.end(), "dataref registered before removal");
    datarefs.erase(ref);
}

XPLMMenuID XPLMFindPluginsMenu() { return reinterpret_cast<XPLMMenuID>(plugins); }
std::map<int, std::string> menu_labels;
int XPLMAppendMenuItem(XPLMMenuID, const char* name, void*, int) { menu_labels[current] = name; return 0; }
void XPLMSetMenuItemName(XPLMMenuID, int, const char* name, int) { menu_labels[current] = name; }
void XPLMRemoveMenuItem(XPLMMenuID, int) {}
XPLMMenuID XPLMCreateMenu(const char*, XPLMMenuID, int, XPLMMenuHandler_f handler, void* owner) {
    plugins[current].menu = handler;
    plugins[current].menu_data = owner;
    return reinterpret_cast<XPLMMenuID>(&plugins[current]);
}
void XPLMDestroyMenu(XPLMMenuID) {}
void XPLMRegisterFlightLoopCallback(XPLMFlightLoop_f callback, float, void* owner) {
    plugins[current].flight = callback;
    plugins[current].flight_data = owner;
}
void XPLMSetFlightLoopCallbackInterval(XPLMFlightLoop_f callback, float interval, int relative, void* owner) {
    require(callback == plugins[1].flight && owner == plugins[1].flight_data &&
            interval == -1.f && relative == 1, "fast capture schedules the next flight cycle");
    ++rescheduled;
}
void XPLMUnregisterFlightLoopCallback(XPLMFlightLoop_f, void*) { plugins[current].flight = nullptr; }
XPLMCommandRef XPLMCreateCommand(const char*, const char*) { return reinterpret_cast<XPLMCommandRef>(&plugins[current]); }
void XPLMRegisterCommandHandler(XPLMCommandRef, XPLMCommandCallback_f callback, int, void* owner) {
    plugins[current].command = callback; plugins[current].command_data = owner;
}
void XPLMUnregisterCommandHandler(XPLMCommandRef, XPLMCommandCallback_f, int, void*) { plugins[current].command = nullptr; }

void XPLMGetScreenBoundsGlobal(int* left, int* top, int* right, int* bottom) {
    *left = 0; *top = 1024; *right = 1280; *bottom = 0;
}
void XPLMGetMouseLocationGlobal(int* x, int* y) { *x = mouse_x; *y = mouse_y; }
XPLMWindowID XPLMCreateWindowEx(XPLMCreateWindow_t* params) {
    auto& plugin = plugins[current];
    auto& window = params->decorateAsFloatingWindow == xplm_WindowDecorationRoundRectangle ? plugin.window : plugin.overlay;
    window = *params;
    return reinterpret_cast<XPLMWindowID>(&window);
}
void XPLMDestroyWindow(XPLMWindowID) {}
int XPLMGetWindowIsVisible(XPLMWindowID id) { return reinterpret_cast<XPLMCreateWindow_t*>(id)->visible; }
void XPLMSetWindowIsVisible(XPLMWindowID id, int visible) { reinterpret_cast<XPLMCreateWindow_t*>(id)->visible = visible; }
void XPLMBringWindowToFront(XPLMWindowID) {}
void XPLMSetWindowTitle(XPLMWindowID, const char*) {}
void XPLMTakeKeyboardFocus(XPLMWindowID id) {
    if (keyboard_window && keyboard_window != id) {
        auto& window = *reinterpret_cast<XPLMCreateWindow_t*>(keyboard_window);
        window.handleKeyFunc(id, 0, 0, 0, window.refcon, 1);
    }
    keyboard_window = id;
}
void XPLMGetWindowGeometry(XPLMWindowID id, int* left, int* top, int* right, int* bottom) {
    const auto& w = *reinterpret_cast<XPLMCreateWindow_t*>(id);
    *left = w.left; *top = w.top; *right = w.right; *bottom = w.bottom;
}
void XPLMSetWindowGeometry(XPLMWindowID id, int left, int top, int right, int bottom) {
    auto& w = *reinterpret_cast<XPLMCreateWindow_t*>(id);
    w.left = left; w.top = top; w.right = right; w.bottom = bottom;
}
void XPLMSetWindowResizingLimits(XPLMWindowID id, int minimum_width, int, int, int) {
    if (current == 1 && id == reinterpret_cast<XPLMWindowID>(&plugins[1].window))
        settings_min_width = minimum_width;
}
void* XPLMCreateTexture(const unsigned char* rgba, int width, int height) {
    require(rgba && width > 0 && height > 0, "font atlas");
    return &plugins[current];
}
void XPLMDestroyTexture(void*) {}
void XPLMTransformPush() {}
void XPLMTransformPop() {}
void XPLMTransformTranslate(float, float) {}
void XPLMTransformScale(float, float) {}
void XPLMDrawCalls(const XPLMMesh_t* mesh, int count, const XPLMDrawCall_t* commands) {
    require(mesh && mesh->vertex_count > 0 && mesh->index_count > 0, "draw mesh");
    vertices += mesh->vertex_count;
    if (draw_color_probe && !draw_color_probe->matched) {
        for (int i = 0; i < mesh->vertex_count; ++i) {
            ImDrawVert vertex;
            std::memcpy(&vertex, mesh->vertices + 5 * i, sizeof(vertex));
            if (vertex.pos.y > draw_color_probe->top && vertex.pos.y < draw_color_probe->bottom &&
                vertex.col == draw_color_probe->color) {
                draw_color_probe->matched = true;
                break;
            }
        }
    }
    for (int i = 0; i < count; ++i) {
        const auto& call = commands[i];
        require(call.tex_ref != nullptr && call.element_count % 3 == 0, "draw call");
        if (activity_card_bounds) {
            for (int index = call.idx_offset; index < call.idx_offset + call.element_count; index += 3) {
                ImDrawVert triangle[3];
                for (int corner = 0; corner < 3; ++corner) {
                    const auto vertex = call.vtx_offset + mesh->indices[index + corner];
                    std::memcpy(&triangle[corner], mesh->vertices + 5 * vertex, sizeof(ImDrawVert));
                }
                if (!std::all_of(std::begin(triangle), std::end(triangle), [](const auto& vertex) {
                    return vertex.col == IM_COL32(42, 45, 51, 255);
                })) continue;
                const auto y = {triangle[0].pos.y, triangle[1].pos.y, triangle[2].pos.y};
                activity_card_bounds->emplace_back(std::min(y), std::max(y));
            }
        }
        ++drawn;
    }
}

static fs::path install_clipboard_fixture(const fs::path& root) {
    const auto copy_tool = root / "bin/wl-copy";
    const char* block_tool = "if [ -e \"$XSL_TEST_CLIPBOARD.block\" ]; then\n"
        "  echo $$ > \"$XSL_TEST_CLIPBOARD.pid\"\n"
        "  exec sleep 15\n"
        "fi\n";
    std::ofstream(copy_tool) << "#!/bin/sh\n" << block_tool
        << "[ -e \"$XSL_TEST_CLIPBOARD.fail\" ] && exit 1\ncat > \"$XSL_TEST_CLIPBOARD\"\n";
    fs::permissions(copy_tool, fs::perms::owner_exec, fs::perm_options::add);
    const auto paste_tool = root / "bin/wl-paste";
    std::ofstream(paste_tool) << "#!/bin/sh\n" << block_tool << "sleep 0.05\ncat \"$XSL_TEST_CLIPBOARD\"\n";
    fs::permissions(paste_tool, fs::perms::owner_exec, fs::perm_options::add);
    const auto clipboard = root / "clipboard.txt";
    const char* inherited_path = std::getenv("PATH");
    const auto tool_path = (root / "bin").string() + ":" + (inherited_path ? inherited_path : "");
    require(setenv("PATH", tool_path.c_str(), 1) == 0 &&
            setenv("WAYLAND_DISPLAY", "xsl-test", 1) == 0 &&
            setenv("XSL_TEST_CLIPBOARD", clipboard.c_str(), 1) == 0 &&
            unsetenv("DISPLAY") == 0, "isolated clipboard fixture");
    return clipboard;
}

static void check_scroll_page() {
    bool overflow = false, scrollbar = false, rounded_track = false, thumb_over_track = false;
    bool neutral_separator = false, inset_ends = false;
    float width = 0.f, content_width = 0.f, scrollbar_width = 0.f, scroll_y = 0.f;
    bool fixed_root = false;
    Window window([&] {
        auto* draw = ImGui::GetWindowDrawList();
        const auto* root = ImGui::GetCurrentWindow();
        fixed_root = !root->ScrollbarY && root->Scroll.y == 0.f && root->ScrollMax.y == 0.f;
        const auto bottom = root->InnerRect.Max.y;
        push_settings_style();
        const int separator_index = draw->IdxBuffer.Size;
        require(begin_settings_tabs("settings-tabs"), "tab bar is visible");
        const auto tab = ImGui::GetCurrentTabBar()->BarRect;
        const auto border = ImGui::GetColorU32(ImGuiCol_Border);
        neutral_separator = draw->IdxBuffer.Size - separator_index == 6;
        for (int i = separator_index; i < draw->IdxBuffer.Size; ++i) {
            const auto& vertex = draw->VtxBuffer[draw->IdxBuffer[i]];
            neutral_separator &= vertex.col == border &&
                (vertex.pos.y == tab.Max.y || vertex.pos.y == tab.Max.y - 1.f);
        }
        require(begin_settings_tab("Settings"), "settings tab is active");
        const int first_index = draw->IdxBuffer.Size;
        if (begin_scroll_page("test-scroll")) {
            const auto* page = ImGui::GetCurrentWindow();
            width = ImGui::GetWindowWidth();
            content_width = ImGui::GetContentRegionAvail().x;
            scrollbar_width = page->ScrollbarSizes.x;
            scroll_y = ImGui::GetScrollY();
            scrollbar = page->ScrollbarY;
            if (scrollbar) {
                const auto track = ImGui::GetWindowScrollbarRect(ImGui::GetCurrentWindow(), ImGuiAxis_Y);
                constexpr ImU32 background = IM_COL32(33, 33, 36, 255);
                const auto grab = ImGui::GetColorU32(ImGuiCol_ScrollbarGrab);
                inset_ends = track.Min.y - tab.Max.y == 8.f && bottom - track.Max.y == 8.f;
                bool left_edge = false, right_edge = false, square_corner = false;
                thumb_over_track = false;
                for (int i = first_index; i < draw->IdxBuffer.Size; ++i) {
                    const auto& vertex = draw->VtxBuffer[draw->IdxBuffer[i]];
                    if (vertex.col == grab && left_edge && right_edge) thumb_over_track = true;
                    if (vertex.col != background) continue;
                    const bool left = vertex.pos.x <= track.Min.x + 1.5f;
                    const bool right = vertex.pos.x >= track.Max.x - 1.5f;
                    left_edge |= left;
                    right_edge |= right;
                    square_corner |= (left || right) &&
                        (vertex.pos.y <= track.Min.y + 1.5f || vertex.pos.y >= track.Max.y - 1.5f);
                }
                rounded_track = left_edge && right_edge && !square_corner;
            }
            ImGui::Dummy({content_width, overflow ? 1000.f : 20.f});
        }
        ImGui::EndChild();
        ImGui::EndTabItem();
        ImGui::EndTabBar();
        pop_settings_style();
    });
    window.set_scroll_enabled(false);
    window.show("Scrollbar test");
    auto& host = plugins[0].window;
    const auto id = reinterpret_cast<XPLMWindowID>(&host);
    const auto render = [&] {
        for (int frame = 0; frame < 3; ++frame) host.drawWindowFunc(id, host.refcon);
    };
    for (const int window_width : {720, 480}) {
        host.right = host.left + window_width;
        render();
        require(neutral_separator, "a one-unit grey line separates the tabs from the page");
        require(fixed_root && !scrollbar && width > 0.f && content_width == width,
                "short page does not reserve either scrollbar gutter");
        overflow = true;
        render();
        require(scrollbar && content_width == width - scrollbar_width - 8.f, "scrolling page has an eight-unit gutter");
        require(inset_ends, "track and native thumb are inset eight units at both ends");
        require(rounded_track && thumb_over_track, "four rounded track corners and native thumb above the track");
        mouse_x = host.left + 40;
        mouse_y = host.top - 100;
        host.handleMouseWheelFunc(id, mouse_x, mouse_y, 0, -1, host.refcon);
        render();
        require(fixed_root && scroll_y > 0.f, "the wheel scrolls only the page");
        mouse_x = host.right - 4;
        mouse_y = host.top - 100;
        host.handleMouseWheelFunc(id, mouse_x, mouse_y, 0, -3, host.refcon);
        render();
        require(fixed_root, "the outer edge cannot scroll the window");
        mouse_x = mouse_y = 0;
        overflow = false;
        render();
        require(fixed_root && !scrollbar && content_width == width, "scrollbar gutter disappears when the content fits");
    }
}

int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string_view(argv[1]) == "--write-preferences")
            return run_preferences_writer(std::cin, std::cout);
        if (fs::path(argv[0]).filename() == "xsl-engine") return locale_test_engine();
        if (argc == 2 && std::string_view(argv[1]) == "--scroll-page") {
            check_scroll_page();
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "--window-fonts") {
            Window headings([&] {
                const auto& fonts = ImGui::GetIO().Fonts->Fonts;
                require(fonts.Size == 3 && fonts[0]->FontSize == 16 && fonts[1]->FontSize == 18 &&
                        fonts[2]->FontSize == 19, "headings and transcripts have their own baked font sizes");
                if (fonts[0]->FindGlyphNoFallback(0x65e5))
                    require(fonts[2]->FindGlyphNoFallback(0x65e5), "transcripts share the available CJK fallback");
                headings.section_heading("Microphone indicator");
                headings.transcript("Heading select, two seven zero. 日");
            }, 450, 260, {}, xplm_WindowDecorationRoundRectangle, true);
            headings.include_glyphs("日");
            auto& heading_host = plugins[0].window;
            const int before = drawn;
            heading_host.drawWindowFunc(reinterpret_cast<XPLMWindowID>(&heading_host), heading_host.refcon);
            require(drawn > before, "section headings render");
            std::cout << "Window fonts and section headings passed\n";
            return 0;
        }
        const auto root = fs::temp_directory_path() / ("xsl-native-" + std::to_string(
            Clock::now().time_since_epoch().count()));
        struct Fixture {
            fs::path root;
            ~Fixture() { std::error_code ec; fs::remove_all(root, ec); }
        } fixture{root};
        fs::create_directories(root / "bin");
        if (argc == 4 && std::string_view(argv[1]) == "--audio-isolation") {
            const auto fifo = root / "blocked.gguf";
            require(mkfifo(fifo.c_str(), 0600) == 0, "create blocked model fixture");
            Process helper(argv[2]);
            require(helper.start(), "start actual helper");
            std::deque<EngineFrame> frames;
            const auto next = [&] {
                const auto limit = Clock::now() + 3s;
                do {
                    auto update = helper.drain();
                    require(!update.failed, "helper must remain connected");
                    for (auto& frame : update.frames) frames.push_back(std::move(frame));
                    if (!frames.empty()) {
                        auto message = std::move(frames.front().message);
                        frames.pop_front();
                        return message;
                    }
                    std::this_thread::sleep_for(1ms);
                } while (Clock::now() < limit);
                throw std::runtime_error("timed out waiting for helper event");
            };
            require(next().at("type") == "hello", "helper hello");
            require(helper.send({{"type", "configure"}, {"generation", 1}, {"model", parakeet_110m_id},
                        {"path", fifo.string()}, {"sha256", std::string(64, 'a')}, {"preload", true}}), "block model load");
            require(next().at("state") == XSL_MODEL_LOADING, "inference worker is loading");
            require(helper.send({{"type", "microphones"}}) && next().at("type") == "microphones",
                    "enumeration completes before model unblocks");
            require(helper.send({{"type", "begin"}, {"session", 99}, {"generation", 2}, {"injection", argv[3]}}),
                    "attempt mismatched PTT before configuration completes");
            const auto stale = next();
            require(stale.at("type") == "result" && stale.at("session") == 99 &&
                    stale.at("status") == XSL_MODEL_UNAVAILABLE, "invalid generation cannot start capture");
            require(helper.send({{"type", "begin"}, {"session", 1}, {"microphone_test", true}, {"injection", argv[3]}}),
                    "start guided test while inference blocked");
            const auto guided = next();
            require(guided.at("type") == "capture" && guided.at("session") == 1 &&
                    guided.at("first_audio_ns").get<int64_t>() > 0 &&
                    guided.at("level").get<float>() > 0 && guided.at("capture_ms").get<unsigned>() > 0,
                    "guided capture publishes live microphone measurements");
            const auto result = next();
            require(result.at("type") == "result" && result.at("status") == XSL_OK &&
                    result.at("microphone_test") == true, "guided audio completes before model unblocks");
            require(helper.send({{"type", "begin"}, {"session", 2}, {"generation", 1}, {"injection", argv[3]}}),
                    "start an external capture while inference is blocked");
            const auto external = next();
            require(external.at("type") == "capture" && external.at("session") == 2 &&
                    external.at("first_audio_ns").get<int64_t>() > 0 && !external.contains("level"),
                    "external capture confirms the first block without measuring a level");
            require(helper.send({{"type", "cancel"}, {"session", 2}}), "cancel the external capture");
            require(helper.send({{"type", "identify"}, {"ticket", 1}, {"path", fifo.string()},
                                 {"catalog", Json::array()}}) &&
                    helper.send({{"type", "memory"}, {"ticket", 2}}) && next().at("type") == "memory",
                    "file operation queued while the blocked helper remains responsive");
            const auto started = Clock::now();
            helper.stop();
            require(Clock::now() - started < 2s, "forced stop of blocked loader is bounded");
            std::cout << "Audio enumeration and guided test are independent of the blocked model loader\n";
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "--supervision") {
            const auto helper = root / "bin/xsl-engine";
            fs::create_symlink(fs::absolute(argv[0]), helper);
            EngineSupervisor engine(helper);
            require(engine.drain(Clock::now()).fault == EngineSupervisor::Fault::not_running,
                    "the initial stopped state is distinct from a lost connection");
            const auto until = [&](auto predicate) {
                const auto limit = Clock::now() + 3s;
                while (Clock::now() < limit) {
                    if (predicate()) return;
                    std::this_thread::sleep_for(1ms);
                }
                throw std::runtime_error("supervisor transition timed out");
            };
            require(setenv("XSL_TEST_SUPERVISION", "silent", 1) == 0 && engine.restart(Clock::now(), false), "silent helper");
            until([&] { return !engine.transitioning(); });
            require(engine.drain(Clock::now() + 6s).fault == EngineSupervisor::Fault::hello_timeout,
                    "supervisor owns hello timeout");
            require(setenv("XSL_TEST_SUPERVISION", "bad-hello", 1) == 0 && engine.restart(Clock::now(), false), "bad hello");
            until([&] { return engine.drain(Clock::now()).fault == EngineSupervisor::Fault::protocol; });
            require(setenv("XSL_TEST_SUPERVISION", "valid", 1) == 0 && engine.restart(Clock::now(), false), "valid hello");
            until([&] { return engine.drain(Clock::now()).hello.has_value(); });
            require(engine.send({{"type", "fixture_result_then_exit"}}), "ask for terminal event and EOF");
            unsigned results = 0;
            until([&] {
                auto update = engine.drain(Clock::now());
                for (const auto& frame : update.frames) if (frame.message.at("type") == "result") ++results;
                return update.fault == EngineSupervisor::Fault::disconnected;
            });
            require(results == 1, "final result is drained before disconnect");
            require(engine.restart(Clock::now(), false), "start replacement instance");
            until([&] {
                auto update = engine.drain(Clock::now());
                require(update.frames.empty(), "old instance events must not enter the new connection");
                return update.hello.has_value();
            });
            engine.close();

            const auto pressure = [&](const char* command) {
                Process peer(helper);
                require(peer.start() && peer.send({{"type", command}}), "start message pressure fixture");
                until([&] { return peer.failed(); }); // The fixture closes its pipe after writing the result.
                auto inbox = peer.drain();
                require(!inbox.invalid_protocol, "valid telemetry pressure is not a protocol failure");
                return inbox.frames;
            };
            const auto mixed = pressure("fixture_telemetry_pressure");
            std::vector<std::string> reliable;
            unsigned levels = 0, progress = 0;
            for (const auto& frame : mixed) {
                const auto& message = frame.message;
                if (message.at("type") == "level") {
                    if (message.at("session") == 1) {
                        ++levels;
                        require(message.at("level") == 200, "keep the latest level for the active session");
                    }
                } else if (message.at("type") == "download_progress") {
                    if (message.at("ticket") == 1) {
                        ++progress;
                        require(message.at("bytes") == 200, "keep the latest progress for the download");
                    }
                } else {
                    reliable.push_back(message.at("type"));
                }
            }
            require(levels == 1 && progress == 1 && mixed.size() <= 37, "telemetry is coalesced and bounded");
            require(reliable == std::vector<std::string>{"hello", "state", "capture", "result", "download"},
                    "messages that change state or complete a request keep their arrival order");
            const auto full = pressure("fixture_control_pressure");
            require(full.size() == 128 && full.back().message.at("type") == "result", "reliable traffic can replace telemetry");
            for (size_t i = 1; i + 1 < full.size(); ++i)
                require(full[i].message.at("ticket") == i, "all queued replies survive in their original order");

            EngineSupervisor retrying(helper);
            require(setenv("XSL_TEST_SUPERVISION", "bad-hello", 1) == 0, "repeated handshake error fixture");
            auto now = Clock::now();
            const auto protocol_failed = [&] {
                return retrying.drain(Clock::now()).fault == EngineSupervisor::Fault::protocol;
            };
            for (const auto delay : {500ms, 1000ms, 2000ms, 4000ms, 8000ms, 8000ms}) {
                require(retrying.restart(now, true), "automatic restart allowed when cooldown expires");
                until(protocol_failed);
                require(!retrying.restart(now + delay - 1ms, true), "automatic retry respects backoff");
                now += delay;
            }
            const auto manual = now - 7999ms;
            require(setenv("XSL_TEST_SUPERVISION", "valid", 1) == 0 && retrying.restart(manual, false),
                    "manual restart bypasses a pending cooldown");
            until([&] { return retrying.drain(Clock::now()).hello.has_value(); });
            require(!retrying.restart(manual + 7999ms, true), "handshake alone does not reset backoff");
            retrying.observe_service(true, manual);
            retrying.observe_service(true, manual + 10s);
            require(retrying.send({{"type", "fixture_result_then_exit"}}), "simulate helper exit after stable service");
            until([&] { return retrying.drain(Clock::now()).fault == EngineSupervisor::Fault::disconnected; });
            require(setenv("XSL_TEST_SUPERVISION", "bad-hello", 1) == 0 && retrying.restart(manual + 10s, true),
                    "stable service restores the short retry interval");
            until(protocol_failed);
            require(!retrying.restart(manual + 10999ms, true) && retrying.restart(manual + 11s, true),
                    "retry interval starts growing from the initial delay after recovery");
            retrying.close();
            std::cout << "Supervisor handshake, EOF ordering, telemetry pressure and backoff passed\n";
            return 0;
        }
        require(argc == 5, "provider diagnostic engine catalog");
        const bool audit_test = std::string_view(argv[3]) == "--audit-ptt";
        const bool locale_test = audit_test || std::string_view(argv[3]) == "--locale-ptt";
        const bool recovery_test = std::string_view(argv[3]) == "--model-recovery";
        fs::create_symlink(fs::absolute(locale_test || recovery_test ? argv[0] : argv[3]), root / "bin/xsl-engine");
        fs::copy(fs::path(argv[4]).parent_path() / "locales", root / "locales", fs::copy_options::recursive);
        fs::copy_file(argv[4], root / "catalog.json");
        fs::copy_file(fs::path(argv[4]).parent_path() / "NotoSans-Regular.ttf", root / "NotoSans-Regular.ttf");
        prefs = (root / "X-Plane.prf").u8string();
        if (recovery_test) {
            for (const std::string mode : {"moved", "fallback", "restart"}) {
                const auto trace = root / (mode + ".txt");
                const auto previous = (root / "missing.gguf").u8string();
                const bool fallback = mode == "fallback";
                require(setenv("XSL_TEST_MODEL_RECOVERY", mode.c_str(), 1) == 0 &&
                        setenv("XSL_TEST_MODEL_TRACE", trace.c_str(), 1) == 0, "model recovery fixture");
                std::ofstream(root / "x-speech-listen.json") << Json{
                    {"interface_language", "en"}, {"load", 1},
                    {"id", fallback ? parakeet_v3_id : parakeet_v2_id}, {"quant", "Q8_0"}, {"path", previous},
                    {"last_good", {{"id", parakeet_v2_id}, {"quant", "Q8_0"}, {"revision", "fixture"},
                                   {"sha256", std::string(64, 'a')}, {"path", previous}}}};
                load(1, argv[1], root / "64/lin.xpl");
                auto wait_for_state = [&](uint32_t state) {
                    const auto limit = Clock::now() + 3s;
                    do {
                        pump(1);
                        if (read_dataref(XSL_DATAREF_MODEL_STATE) == int(state)) return;
                        std::this_thread::sleep_for(5ms);
                    } while (Clock::now() < limit);
                    std::ifstream log(trace);
                    std::cerr << mode << " expected state " << state << ", observed "
                              << read_dataref(XSL_DATAREF_MODEL_STATE) << '\n' << log.rdbuf();
                    require(false, "expected model state in recovery test");
                };
                if (mode == "restart") {
                    // A configure request immediately displays Loading. Wait for the actual helper
                    // to receive the selection as well before interacting with its settings.
                    wait_for_state(XSL_MODEL_LOADING);
                    for (int i = 0; i < 3; ++i) {
                        std::this_thread::sleep_for(10ms);
                        pump(1);
                    }
                    require(!read_dataref(XSL_DATAREF_SERVICE_READY), "preloading service is unavailable");
                    draw(1);
                    draw(1);
                    click(280, 111); // Restart remains enabled while preloading.
                }
                wait_for_state(XSL_MODEL_READY);
                require(read_dataref(XSL_DATAREF_SERVICE_READY), "valid model makes service available");
                std::ifstream log(trace);
                const std::string attempts{std::istreambuf_iterator<char>(log), std::istreambuf_iterator<char>()};
                const std::string expected = fallback ? "start\nload-fails.gguf\nmissing.gguf\nmoved.gguf\n" :
                    mode == "restart" ? "start\nmoved.gguf\nstart\n" : "start\nmoved.gguf\n";
                if (attempts != expected) std::cerr << mode << " expected:\n" << expected << "observed:\n" << attempts;
                require(attempts == expected, "startup tries candidates in order and never restores an invalid path");
                AsPlugin as(1);
                plugins[1].disable();
                plugins[1].enabled = false;
                plugins[1].stop();
                dlclose(plugins[1].library);
                plugins[1] = {};
            }
            const auto trace = root / "preferences.txt";
            const auto saved_file = root / "x-speech-listen.json";
            const auto custom_folder = root / "Modèles personnels";
            const auto original = (custom_folder / "moved.gguf").u8string();
            const auto replacement = (custom_folder / "replacement.gguf").u8string();
            require(setenv("XSL_TEST_MODEL_RECOVERY", "preferences", 1) == 0 &&
                    setenv("XSL_TEST_MODEL_TRACE", trace.c_str(), 1) == 0, "preferences fixture");
            std::ofstream(saved_file) << Json{{"interface_language", "en"}, {"folder", custom_folder.u8string()},
                {"load", 1}, {"id", parakeet_v2_id}, {"quant", "Q8_0"}, {"path", original}};
            const auto read_trace = [&] {
                std::ifstream file(trace);
                return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
            };
            const auto wait = [&](auto check, const char* message) {
                const auto deadline = Clock::now() + 3s;
                do {
                    pump(1);
                    if (check()) return;
                    std::this_thread::sleep_for(5ms);
                } while (Clock::now() < deadline);
                require(false, message);
            };
            const auto stop_provider = [] {
                AsPlugin as(1);
                plugins[1].disable();
                plugins[1].enabled = false;
                plugins[1].stop();
                dlclose(plugins[1].library);
                plugins[1] = {};
            };
            load(1, argv[1], root / "64/lin.xpl");
            load(2, argv[2], root / "diagnostic/64/lin.xpl");
            wait([] { return read_dataref(XSL_DATAREF_MODEL_STATE) == XSL_MODEL_READY; }, "original model ready");
            draw(1);
            draw(1);
            click(80, 498); // Use this model, below the collapsed model details.
            wait([&] { return read_trace().find("\nreplacement.gguf\n") != std::string::npos; }, "replacement identification requested");
            require(provider_request(XSL_SUBSCRIBE).status == XSL_OK, "subscribe to recognition");
            const auto take = provider_request();
            require(take.status == XSL_OK, "PTT can start while the new model is being identified");
            wait([&] {
                const auto saved = Json::parse(std::ifstream(saved_file), nullptr, false);
                return saved.is_object() && saved.value("path", "") == replacement;
            }, "latest confirmed model saved while PTT is active");
            require(read_dataref(XSL_DATAREF_PTT_BUSY) && read_trace().find("configure replacement.gguf") == std::string::npos,
                    "preference can be saved while the current take keeps the old model");
            stop_provider();
            const auto saved = Json::parse(std::ifstream(saved_file));
            require(saved.at("path") == replacement && saved.at("folder") == custom_folder.u8string() &&
                    saved.at("last_good").at("path") == original, "shutdown preserves selected model, folder and recovery reference");
            load(1, argv[1], root / "64/lin.xpl");
            wait([&] { return read_trace().find("configure replacement.gguf") != std::string::npos &&
                              read_dataref(XSL_DATAREF_MODEL_STATE) == XSL_MODEL_READY; }, "new selection restored after shutdown");
            stop_provider();
            {
                AsPlugin as(2);
                plugins[2].disable();
                plugins[2].stop();
                dlclose(plugins[2].library);
            }
            std::cout << "Model recovery and saving a confirmed model during PTT passed\n";
            return 0;
        }
        if (locale_test) {
            auto dir = root / "locales";
            Json registry = Json::parse(std::ifstream(dir / "catalog.json"));
            const auto english = Json::parse(std::ifstream(dir / "en.json"));
            InterfaceLocale shipped;
            for (const auto& [code, name] : registry.items()) {
                const auto data = Json::parse(std::ifstream(dir / (code + ".json")));
                require(data.size() == english.size(), "bundled catalog key count");
                shipped.initialize(dir, code);
                for (const auto& [key, reference] : english.items())
                    require(data.at(key) == shipped.lookup(key.c_str(), false), "complete valid shipped translation");
            }
            registry["it"] = "Italiano";
            registry["../escape"] = "Invalid path";
            std::ofstream(dir / "catalog.json") << registry;
            std::ofstream(dir / "it.json") << R"({"settings":"Impostazioni","show_diagnostic":"Apri diagnostica","no_requests":false,"seconds_remaining":"%n","close":"##invalid"})";
            InterfaceLocale locale;
            locale.initialize(dir, "it");
            require(!locale.languages().count("../escape") &&
                    std::string(locale.lookup("settings", true)) == "Impostazioni###settings" &&
                    std::string(locale.lookup("seconds_remaining", false)) == "%u s remaining" &&
                    std::string(locale.lookup("no_requests", false)) == "No requests" &&
                    std::string(locale.lookup("close", false)) == "Close", "partial catalog and format fallback");
            std::ofstream(dir / "it.json", std::ios::app) << "broken";
            require(!locale.refresh() && std::string(locale.lookup("settings", false)) == "Impostazioni",
                    "active locale remains cached");
            locale.initialize(dir, "it");
            require(std::string(locale.lookup("settings", false)) == "Settings", "malformed catalog");
            locale.initialize(root / "missing", "unknown");
            require(locale.preference() == "auto" && std::string(locale.lookup("settings", true)) == "Settings###settings",
                    "embedded English and stable widget identity");
            std::ofstream(dir / "it.json") << R"({"settings":"Impostazioni","show_diagnostic":"Apri diagnostica"})";

            const auto audit_trace = root / "scratch.txt";
            const auto microphone_trace = root / "microphones.txt";
            if (audit_test) {
                std::ofstream(root / "x-speech-listen.json") <<
                    R"({"microphone":42,"beam_width":3,"sidetone":true,"idle_minutes":19})";
                require(setenv("XSL_TEST_SCRATCH_TRACE", audit_trace.c_str(), 1) == 0 &&
                        setenv("XSL_TEST_EXIT_AFTER_RESULT", "1", 1) == 0, "transport fixture settings");
            } else {
                require(setenv("XSL_TEST_MICROPHONES_TRACE", microphone_trace.c_str(), 1) == 0,
                        "microphone refresh fixture");
            }
            load(1, argv[1], root / "64/lin.xpl");
            load(2, argv[2], root / "diagnostic/64/lin.xpl");
            auto until = [&](auto condition, const char* message) {
                const auto limit = Clock::now() + 3s;
                do {
                    pump(1);
                    pump(2);
                    if (condition()) return;
                    std::this_thread::sleep_for(5ms);
                } while (Clock::now() < limit);
                require(false, message);
            };
            until([] { return read_dataref(XSL_DATAREF_MODEL_STATE) == XSL_MODEL_READY; }, "fixture model ready");
            if (audit_test) {
                std::string first_scratch;
                std::ifstream scratch_file(audit_trace);
                std::getline(scratch_file, first_scratch);
                require(!first_scratch.empty() && fs::exists(fs::u8path(first_scratch) / "owned-weights"),
                        "engine can use its parent-owned scratch directory");
                const auto old = provider_request();
                require(old.status == XSL_OK && rescheduled == 1, "accepted PTT wakes the next flight cycle");
                require(provider_request().status == XSL_BUSY && rescheduled == 1, "busy PTT leaves schedule alone");
                require(provider_request(XSL_PTT_CANCEL, old.session).status == XSL_OK &&
                        provider_request(XSL_UNSUBSCRIBE).status == XSL_OK &&
                        provider_request(XSL_SUBSCRIBE).status == XSL_OK, "replace a subscription with a cancellation queued");
                until([] { return read_dataref(XSL_DATAREF_SERVICE_READY); }, "cancel drained");
                require(cancelled_session == 0, "queued cancellation stayed with the old subscription");
                const auto live = provider_request();
                require(live.status == XSL_OK, "replacement subscription starts PTT");
                until([&] { return captured_session == live.session; }, "replacement capture");
                require(provider_request(XSL_PTT_END, live.session).status == XSL_OK, "replacement release");
                std::this_thread::sleep_for(150ms);
                require(provider_request(XSL_GET_STATUS).service_status != XSL_OK,
                        "a status request that drains the helper failure sees the service offline");
                until([&] { return delivered_session == live.session; }, "flushed result delivered before engine EOF");
                require(!read_dataref(XSL_DATAREF_SERVICE_READY), "service is unavailable as soon as the failed helper is drained");
                until([&] { return !fs::exists(fs::u8path(first_scratch)); }, "scratch removed after forced restart");
                until([] { return read_dataref(XSL_DATAREF_MODEL_STATE) == XSL_MODEL_READY; }, "fixture model restored");
                std::string second_scratch;
                std::ifstream next_scratch_file(audit_trace);
                std::getline(next_scratch_file, second_scratch);
                require(second_scratch != first_scratch && fs::exists(fs::u8path(second_scratch) / "owned-weights"),
                        "restart supplies a new scratch directory");
                const auto after_restart = provider_request();
                require(after_restart.status == XSL_OK, "subscription remains active after restart");
                until([&] { return captured_session == after_restart.session; }, "capture after restart");
                require(provider_request(XSL_PTT_END, after_restart.session).status == XSL_OK, "release after restart");
                std::this_thread::sleep_for(150ms);
                until([&] { return delivered_session == after_restart.session; }, "result after forced restart");
                until([&] { return !fs::exists(fs::u8path(second_scratch)); }, "scratch removed after second forced restart");
                until([] { return read_dataref(XSL_DATAREF_MODEL_STATE) == XSL_MODEL_READY; }, "fixture ready before disable");
                const auto during_disable = provider_request();
                require(during_disable.status == XSL_OK, "PTT active when provider disables");
                until([&] { return captured_session == during_disable.session; }, "capture before disable");
                std::string last_scratch;
                std::ifstream current_scratch_file(audit_trace);
                std::getline(current_scratch_file, last_scratch);
                require(!last_scratch.empty() && fs::exists(fs::u8path(last_scratch)), "active helper owns scratch");
                const auto disable_start = Clock::now();
                for (int id : {1, 2}) {
                    AsPlugin as(id);
                    plugins[id].disable();
                    if (id == 1) {
                        const auto elapsed = std::chrono::duration<double, std::milli>(Clock::now() - disable_start).count();
                        require(service_stopped == 1 && cancelled_session != during_disable.session,
                                "active PTT ends with one service-stopped event on disable");
                        require(!fs::exists(fs::u8path(last_scratch)), "disable stops helper and cleans scratch before returning");
                        std::cout << "Provider disable with active PTT and helper cleanup: " << elapsed << " ms\n";
                    }
                    plugins[id].enabled = false;
                    plugins[id].stop();
                    dlclose(plugins[id].library);
                }
                const auto saved = Json::parse(std::ifstream(root / "x-speech-listen.json"));
                require(saved.at("beam_width") == 3 && !saved.contains("sidetone") && saved.at("idle_minutes") == 19,
                        "a malformed microphone preference leaves other settings intact");
                return 0;
            }
            draw(1); // Open Settings.
            click(125, 28); // Enter Microphone.
            click(625, 116); // Refresh devices manually.
            click(42, 28); // Return to Settings.
            const auto session = provider_request();
            require(session.status == XSL_OK, "PTT accepted");
            until([&] { return captured_session == session.session; }, "capture started");
            require(fs::file_size(microphone_trace) == 2,
                    "opening Settings and Microphone shares one scan, and the refresh button starts another");
            language = xplm_Language_Italian;
            draw(1);
            draw(2);
            require(menu_labels[1] == "Impostazioni" && menu_labels[2] == "Apri diagnostica", "fourth locale during capture");
            auto& settings_window = plugins[1].window;
            settings_window.bottom = settings_window.top - 1800;
            draw(1);
            draw(1);
            click(80, 1034);
            draw(1);
            click(100, 1171); // Français in the expanded interface-language selector.
            require(menu_labels[1] == "Réglages" && menu_labels[2] == "Afficher le diagnostic", "manual override reaches both plugins");
            language = xplm_Language_English;
            draw(1);
            draw(2);
            require(menu_labels[1] == "Réglages" && menu_labels[2] == "Afficher le diagnostic", "override survives simulator language change");
            require(read_dataref(XSL_DATAREF_PTT_BUSY) && read_dataref(XSL_DATAREF_SERVICE_READY), "PTT survives UI change");
            require(provider_request(XSL_PTT_END, session.session).status == XSL_OK, "release original PTT");
            until([&] { return delivered_session == session.session; }, "original subscriber received the result");
            require(delivered_text == "Heading select." && delivered_language == "en", "transcript and ASR language preserved");
            const auto followup = provider_request();
            require(followup.status == XSL_OK, "second activity request accepted");
            until([&] { return captured_session == followup.session; }, "second capture started");
            require(provider_request(XSL_PTT_END, followup.session).status == XSL_OK, "release second request");
            until([&] { return delivered_session == followup.session; }, "second result added to activity");
            click(255, 28); // Activity.
            std::vector<std::pair<float, float>> spans;
            vertices = 0;
            activity_card_bounds = &spans;
            draw(1);
            activity_card_bounds = nullptr;
            // ImGui can draw multiple child backgrounds in the parent's mesh.
            std::sort(spans.begin(), spans.end());
            std::vector<std::pair<float, float>> cards;
            for (const auto& [top, bottom] : spans) {
                if (cards.empty() || top > cards.back().second) cards.emplace_back(top, bottom);
                else cards.back().second = std::max(cards.back().second, bottom);
            }
            require(cards.size() == 2, "two activity card backgrounds");
            // Rounded borders have a half-pixel antialiasing edge on each side.
            require(cards[1].first - cards[0].second >= 8.f && cards[1].first - cards[0].second <= 9.f,
                    "eight units between activity cards");
            require(cards[0].second - cards[0].first >= 83.f && cards[0].second - cards[0].first <= 84.f,
                    "three-line activity card is 84 units high");
            const auto collapsed_card = vertices;
            const auto card_heading_y = static_cast<int>(cards[0].first) + 20;
            mouse_x = settings_window.left + 49;
            mouse_y = settings_window.top - card_heading_y;
            draw(1);
            vertices = 0;
            draw(1);
            require(vertices == collapsed_card, "hovering an activity heading adds no background");
            click(49, card_heading_y);
            vertices = 0;
            draw(1);
            require(vertices > collapsed_card, "expanding the request draws recognition and timing details");
            click(49, card_heading_y + 50);
            vertices = 0;
            draw(1);
            require(vertices == collapsed_card, "clicking the request details collapses the card");
            click(65, card_heading_y + 46);
            vertices = 0;
            draw(1);
            require(vertices > collapsed_card, "clicking the collapsed transcript preview expands the card");

            const auto overflow = provider_request();
            require(overflow.status == XSL_OK, "PTT accepted before flooding Activity");
            for (int i = 0; i < 1000; ++i) {
                require(provider_request().status == XSL_BUSY, "busy requests enter the bounded Activity history");
                draw(1);
            }
            require(provider_request(XSL_PTT_CANCEL, overflow.session).status == XSL_OK,
                    "the active request survives overflowing the history");
            until([] { return read_dataref(XSL_DATAREF_SERVICE_READY); }, "overflow capture cancelled");

            click(125, 28); // Microphone.
            click(80, 408); // Start the guided test.
            require(read_dataref(XSL_DATAREF_PTT_BUSY), "Microphone tab can start the guided test");
            click(255, 28); // Leave Microphone with the capture active.
            require(!read_dataref(XSL_DATAREF_PTT_BUSY), "switching tabs cancels the guided test");
            until([] { return read_dataref(XSL_DATAREF_SERVICE_READY); }, "guided test cancellation drained");

            const auto clipboard = install_clipboard_fixture(root);
            const auto copy_report = [&](const char* description) {
                fs::remove(clipboard);
                click(367, 28); // Diagnostic.
                click(93, 68); // Copy diagnostics.
                std::string report;
                until([&] {
                    std::ifstream input(clipboard);
                    report.assign(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
                    DrawColorProbe probe{IM_COL32(163, 171, 184, 255)};
                    draw_color_probe = &probe;
                    draw(1);
                    draw_color_probe = nullptr;
                    return !report.empty() && probe.matched;
                }, description);
                return report;
            };
            const std::string timing_heading = "\nTemps du dernier test\n";
            const auto before_test = copy_report("copied diagnostics before any local test");
            require(before_test.find(timing_heading) == std::string::npos &&
                    before_test.find("Appui au premier bloc audio") == std::string::npos,
                    "client PTT timings stay in Activity");

            click(206, 28); // Test.
            const auto test_has_color = [&](ImU32 color) {
                DrawColorProbe probe{color, false, 40.f, 195.f};
                draw_color_probe = &probe;
                draw(1);
                draw_color_probe = nullptr;
                return probe.matched;
            };
            const auto meter_fill = IM_COL32(99, 150, 209, 255);
            require(test_has_color(IM_COL32(145, 214, 173, 255)), "test is ready before pressing PTT");
            require(!test_has_color(meter_fill), "the idle PTT gauge is empty");
            const auto window_id = reinterpret_cast<XPLMWindowID>(&settings_window);
            mouse_x = settings_window.left + 120;
            mouse_y = settings_window.top - 125;
            draw(1);
            settings_window.handleMouseClickFunc(window_id, mouse_x, mouse_y, xplm_MouseDown, settings_window.refcon);
            draw(1);
            require(read_dataref(XSL_DATAREF_PTT_BUSY), "local microphone test started");
            until([&] { return test_has_color(meter_fill); }, "incoming audio lights the PTT gauge");
            settings_window.handleMouseClickFunc(window_id, mouse_x, mouse_y, xplm_MouseUp, settings_window.refcon);
            require(!test_has_color(meter_fill), "releasing PTT clears the gauge");
            until([] { return !read_dataref(XSL_DATAREF_PTT_BUSY); }, "local microphone test completed");
            require(test_has_color(IM_COL32(145, 214, 173, 255)), "test returns to ready after transcription");
            const auto microphone_report = copy_report("copied diagnostics after the microphone test");
            const auto timing_pos = microphone_report.find(timing_heading);
            require(timing_pos != std::string::npos &&
                    microphone_report.find("Appui au premier bloc audio: ", timing_pos) != std::string::npos &&
                    microphone_report.find("Premier bloc à la confirmation X‑Plane: ", timing_pos) != std::string::npos &&
                    microphone_report.find("Relâchement au résultat: ", timing_pos) != std::string::npos &&
                    microphone_report.find(": —", timing_pos) == std::string::npos,
                    "all three available measurements are copied with the microphone test");

            click(206, 28); // Test.
            click(120, 220); // Test the built-in recording.
            require(read_dataref(XSL_DATAREF_PTT_BUSY), "built-in recording test started");
            until([] { return !read_dataref(XSL_DATAREF_PTT_BUSY); }, "built-in recording test completed");
            const auto reference_report = copy_report("copied diagnostics after the built-in recording");
            require(reference_report.find("Résultat depuis le lancement: ") != std::string::npos &&
                    reference_report.find("Appui au premier bloc audio") == std::string::npos &&
                    reference_report.find("Relâchement au résultat") == std::string::npos,
                    "a file test replaces the microphone timings");

            for (int id : {2, 1}) {
                AsPlugin as(id);
                plugins[id].disable();
                plugins[id].enabled = false;
                plugins[id].stop();
                dlclose(plugins[id].library);
            }
            auto saved = Json::parse(std::ifstream(root / "x-speech-listen.json"));
            require(saved.at("interface_language") == "fr" && saved.at("language") == "auto", "UI preference stored independently");
            load(1, argv[1], root / "64/lin.xpl");
            require(menu_labels[1] == "Réglages", "manual language restored on reload");
            {
                AsPlugin as(1);
                plugins[1].disable();
                plugins[1].enabled = false;
                plugins[1].stop();
                dlclose(plugins[1].library);
            }
            return 0;
        }
        const auto clipboard = install_clipboard_fixture(root);
        const auto block = clipboard.string() + ".block";
        const auto marker = clipboard.string() + ".pid";
        std::ofstream(block) << "block";
        for (const auto& text : {std::optional<std::string>("diagnostics"), std::optional<std::string>{}}) {
            pid_t tool = 0;
            Clock::time_point cancelled;
            {
                ClipboardTask task;
                require(task.start(text), "start a blocked clipboard operation");
                const auto deadline = Clock::now() + 1s;
                do {
                    if (std::ifstream(marker) >> tool) break;
                    std::this_thread::sleep_for(5ms);
                } while (Clock::now() < deadline);
                require(tool > 0, "the clipboard tool reached its blocking operation");
                cancelled = Clock::now();
            }
            require(Clock::now() - cancelled < 250ms && kill(tool, 0) < 0 && errno == ESRCH,
                    "closing the clipboard worker promptly stops and reaps a blocked tool");
            require(fs::remove(marker), "remove the clipboard operation marker");
        }
        require(fs::remove(block), "restore normal clipboard fixture");

        load(1, argv[1], root / "64/lin.xpl");
        load(2, argv[2], root / "diagnostic/64/lin.xpl");
        require(plugins[1].title == "X-Speech Listen" && plugins[2].title == "X-Speech Listen Diagnostic",
                "providers advertise the new product name");
        require(plugins[1].signature == "wiksa.x-speech-listen",
                "clients discover Listen by its public provider signature");
        require(menu_labels[1] == "Réglages" && menu_labels[2] == "Afficher le diagnostic", "French menus");
        require(datarefs.size() == 3, "published datarefs");
        require(!read_dataref(XSL_DATAREF_SERVICE_READY), "offline before first engine handshake");
        wait_for_engine(true);
        require(read_dataref(XSL_DATAREF_MODEL_STATE) == XSL_MODEL_MISSING &&
                !read_dataref(XSL_DATAREF_PTT_BUSY), "ready engine with no model or PTT");
        draw(1);
        language = xplm_Language_English;
        draw(1);
        language = xplm_Language_Spanish;
        auto& provider_window = plugins[1].window;
        const int default_right = provider_window.right;
        const int default_bottom = provider_window.bottom;
        require(default_right - provider_window.left == 720 && provider_window.top - default_bottom == 610 &&
                settings_min_width == 480, "settings open at 720 by 610 and can shrink to 480 wide");
        provider_window.right = provider_window.left + settings_min_width;
        provider_window.bottom = provider_window.top - 460;
        draw(1);
        draw(2);
        require(menu_labels[1] == "Ajustes" && menu_labels[2] == "Mostrar diagnóstico", "menus follow simulator language");
        language = xplm_Language_English;
        draw(1);
        click(252, 28);
        vertices = 0;
        draw(1);
        const int empty_activity = vertices;
        require(provider_request().status == XSL_MODEL_UNAVAILABLE, "diagnostic subscribed to provider");
        {
            AsPlugin as(2);
            require(plugins[2].command != nullptr, "assignable command");
            plugins[2].command(nullptr, xplm_CommandBegin, plugins[2].command_data);
            plugins[2].command(nullptr, xplm_CommandEnd, plugins[2].command_data);
        }
        draw(1);
        vertices = 0;
        draw(1);
        require(vertices > empty_activity, "Activity displays rejected requests");
        click(327, 28);
        draw(1);
        const auto draws_copy_feedback = [](ImU32 color) {
            DrawColorProbe probe{color};
            draw_color_probe = &probe;
            draw(1);
            draw_color_probe = nullptr;
            return probe.matched;
        };
        const auto wait_for_copy_feedback = [&](ImU32 color) {
            const auto deadline = Clock::now() + 2s;
            do {
                if (draws_copy_feedback(color)) return true;
                std::this_thread::sleep_for(10ms);
            } while (Clock::now() < deadline);
            return false;
        };
        constexpr auto muted = IM_COL32(163, 171, 184, 255);
        constexpr auto red = IM_COL32(237, 148, 150, 255);
        require(!draws_copy_feedback(muted) && !draws_copy_feedback(red), "copy feedback row starts empty");
        click(93, 68);
        const auto copy_deadline = Clock::now() + 2s;
        std::string report;
        do {
            std::ifstream file(clipboard);
            report.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
            if (report.find("MODEL_UNAVAILABLE") != std::string::npos) break;
            std::this_thread::sleep_for(10ms);
        } while (Clock::now() < copy_deadline);
        require(report.find("X-Plane / SDK: 12440 / 440\nABI: 1\n") != std::string::npos &&
                report.find("MODEL_UNAVAILABLE") != std::string::npos &&
                report.find(root.string()) == std::string::npos, "copied diagnostics contain only technical data");
        require(wait_for_copy_feedback(muted), "copy success renders in muted grey");
        auto fail_copy = clipboard;
        fail_copy += ".fail";
        std::ofstream(fail_copy) << "fail";
        click(93, 68);
        require(wait_for_copy_feedback(red), "copy failure renders in red");
        require(fs::remove(fail_copy), "restore fixture clipboard");
        provider_window.right = default_right;
        provider_window.bottom = default_bottom;
        click(48, 28);
        draw(1);
        click(320, 111); // Restart engine.
        require(!read_dataref(XSL_DATAREF_SERVICE_READY), "manual restart marks service offline");
        provider_request();
        wait_for_engine();
        require(read_dataref(XSL_DATAREF_MODEL_STATE) == XSL_MODEL_MISSING &&
                !read_dataref(XSL_DATAREF_PTT_BUSY), "idle after restart");
        fs::remove(clipboard);
        click(367, 28); // Diagnostics.
        click(93, 68); // Copy diagnostics.
        std::string restarted_report;
        const auto report_deadline = Clock::now() + 2s;
        do {
            draw(1);
            std::ifstream file(clipboard);
            restarted_report.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
            if (restarted_report.find("MODEL_UNAVAILABLE") != std::string::npos) break;
            std::this_thread::sleep_for(10ms);
        } while (Clock::now() < report_deadline);
        require(restarted_report.find("MODEL_UNAVAILABLE") != std::string::npos &&
                restarted_report.find("ENGINE_LOST") == std::string::npos &&
                restarted_report.find("ENGINE_RESTARTING") == std::string::npos,
                "startup, a manual restart and a request during restart are not engine incidents");
        provider_window.right = provider_window.left + 560;
        provider_window.bottom = provider_window.top - 460;
        click(252, 28);
        draw(1);
        vertices = 0;
        draw(1);
        require(vertices > empty_activity, "manual restart preserves activity");
        require(provider_request().status == XSL_MODEL_UNAVAILABLE, "manual restart preserves subscription");

        provider_window.right = default_right;
        provider_window.bottom = provider_window.top - 838;
        click(48, 28);
        constexpr int folder_field_y = 674;
        click(100, folder_field_y); // Models folder text field.
        draw(1);
        const auto window_id = reinterpret_cast<XPLMWindowID>(&provider_window);
        require(keyboard_window == window_id, "models folder field captures keyboard focus");
        const auto key = [&](char character, XPLMKeyFlags flags, char virtual_key = 0) {
            provider_window.handleKeyFunc(window_id, character, flags, virtual_key, provider_window.refcon, 0);
        };
        key(0, xplm_ControlFlag | xplm_DownFlag, 'A');
        draw(1);
        key(0, xplm_UpFlag, 'A');
        const auto model_folder = root / fs::u8path(u8"Modèles 東京");
        fs::create_directory(model_folder);
        std::ofstream(clipboard) << model_folder.u8string();
        const auto paste = [&] {
            key(0, xplm_ControlFlag | xplm_DownFlag, 'V');
            key(0, xplm_UpFlag, 'V');
        };
        const auto draw_while_pasting = [&] {
            for (int frame = 0; frame < 30; ++frame) {
                std::this_thread::sleep_for(10ms);
                draw(1);
            }
        };
        paste();
        draw_while_pasting();
        std::ofstream(clipboard) << "Discard this text after switching tabs";
        paste();
        click(252, 28); // Switch tabs before the clipboard tool returns.
        draw_while_pasting();
        require(!keyboard_window, "switching tabs releases keyboard focus");
        click(48, 28);
        click(100, folder_field_y); // Field has the same position while the draft differs.
        key(0, xplm_ControlFlag | xplm_DownFlag, 'A');
        draw(1);
        key(0, xplm_UpFlag, 'A');
        fs::remove(clipboard);
        key(0, xplm_ControlFlag | xplm_DownFlag, 'C');
        draw(1);
        key(0, xplm_UpFlag, 'C');
        const auto copy_field_deadline = Clock::now() + 2s;
        std::string copied_path;
        do {
            draw(1);
            std::ifstream file(clipboard);
            copied_path.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
            if (copied_path == model_folder.u8string()) break;
            std::this_thread::sleep_for(10ms);
        } while (Clock::now() < copy_field_deadline);
        require(copied_path == model_folder.u8string(), "folder clipboard preserves Unicode and ignores a paste after focus loss");
        click(52, 746); // Apply is below the active path shown while editing.
        draw(1);
        require(!keyboard_window, "applying models folder releases keyboard focus");
        const auto wait_for_folder = [&](const fs::path& expected) {
            const auto deadline = Clock::now() + 2s;
            do {
                pump(1);
                const auto saved = Json::parse(std::ifstream(root / "x-speech-listen.json"), nullptr, false);
                if (saved.is_object() && saved.value("folder", "") == expected.u8string()) return;
                std::this_thread::sleep_for(10ms);
            } while (Clock::now() < deadline);
            require(false, "models folder preference saved");
        };
        wait_for_folder(model_folder);
        click(201, 716); // Use default on Linux, where Browse is absent.
        wait_for_folder(root / "models");

        click(180, 111); // Suspend.
        require(!read_dataref(XSL_DATAREF_SERVICE_READY) &&
                provider_request().status == XSL_ENGINE_SUSPENDED,
                "suspending the live engine blocks PTT without dropping the subscription");
        const auto resume_deadline = Clock::now() + 3s;
        do {
            pump(1);
            if (provider_request(XSL_GET_STATUS).service_status == XSL_ENGINE_SUSPENDED)
                click(180, 111); // Resume once the engine has stopped.
            if (read_dataref(XSL_DATAREF_SERVICE_READY)) break;
            std::this_thread::sleep_for(10ms);
        } while (Clock::now() < resume_deadline);
        require(read_dataref(XSL_DATAREF_SERVICE_READY) && provider_request().status == XSL_MODEL_UNAVAILABLE,
                "resumed engine retains the same subscriber");

        const auto disable_deadline = Clock::now() + 3s;
        do {
            pump(1);
            click(55, 111); // Disable engine once the startup scan has finished.
            if (provider_request(XSL_GET_STATUS).service_status == XSL_ENGINE_DISABLED) break;
            std::this_thread::sleep_for(10ms);
        } while (Clock::now() < disable_deadline);
        require(provider_request().status == XSL_ENGINE_DISABLED, "disabled engine rejects PTT");

        for (int id : {1, 2}) {
            AsPlugin as(id);
            auto& plug = plugins[id];
            plug.disable();
            plug.enabled = false;
            if (id == 1) {
                require(datarefs.size() == 3 && !read_dataref(XSL_DATAREF_SERVICE_READY) &&
                        read_dataref(XSL_DATAREF_MODEL_STATE) == XSL_MODEL_MISSING &&
                        !read_dataref(XSL_DATAREF_PTT_BUSY), "disabled provider reports defaults");
            }
            plug.stop();
            require(datarefs.empty(), "datarefs unregistered at stop");
            require(plug.flight == nullptr, "flight loop unregistered");
            dlclose(plug.library);
        }
        std::ofstream(root / "catalog.json") << "[{\"id\":\"incomplete-entry\"}]";
        const auto preferences = root / "x-speech-listen.json";
        auto saved = Json::parse(std::ifstream(preferences));
        require(saved.at("engine_enabled") == false, "disabled state is persisted");
        saved.update({{"show_micro_indicator", true}, {"show_micro_requester", true}, {"micro_opacity", 50}});
        std::ofstream(preferences) << saved;
        load(1, argv[1], root / "64/lin.xpl");
        pump(1);
        require(!read_dataref(XSL_DATAREF_SERVICE_READY) &&
                provider_request(XSL_GET_STATUS, 0, 1).service_status == XSL_ENGINE_DISABLED,
                "provider restores the saved disabled state");
        draw(1);
        click(55, 111); // Enable engine.
        require(provider_request(XSL_GET_STATUS, 0, 1).service_status == XSL_ENGINE_RESTARTING,
                "enable starts engine from the persisted disabled state");
        wait_for_engine();
        draw(1);
        {
            AsPlugin as(1);
            auto& overlay = plugins[1].overlay;
            const auto id = reinterpret_cast<XPLMWindowID>(&overlay);
            require(overlay.visible && overlay.decorateAsFloatingWindow == xplm_WindowDecorationSelfDecorated,
                    "saved indicator opens as its own window");
            const int before = drawn;
            overlay.drawWindowFunc(id, overlay.refcon);
            require(drawn > before, "microphone indicator draws independently");
            const int old_left = overlay.left, old_top = overlay.top;
            const int x = old_left + 60, y = old_top - 20;
            overlay.handleMouseClickFunc(id, x, y, xplm_MouseDown, overlay.refcon);
            overlay.handleMouseClickFunc(id, x + 40, y + 25, xplm_MouseDrag, overlay.refcon);
            overlay.handleMouseClickFunc(id, x + 40, y + 25, xplm_MouseUp, overlay.refcon);
            require(overlay.left == old_left + 40 && overlay.top == old_top + 25, "microphone indicator drags");
        }
        {
            AsPlugin as(1);
            plugins[1].disable();
            plugins[1].enabled = false;
            plugins[1].stop();
            dlclose(plugins[1].library);
        }
        std::cout << "Native modules, PTT, datarefs, engine restart and ImGui drawing passed in the SDK test host\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
