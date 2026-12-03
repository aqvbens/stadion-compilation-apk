// Launcher shown inside the game window when the port is started without a ROM argument (macOS, Linux, Windows). Same
// design as the macOS app's launcher (tools/launcher/Launcher.swift): four player cards with the Game Boy cartridge
// of each Transfer Pak (picture, game, trainer from the save, save file) and a bar with the Stadium ROM, its save and
// PLAY. The choices are remembered in stadion.cfg.json and passed to the game the way the command line does
// (PORT_FLASH_FILE, PORT_GB_ROM*, PORT_GB_SAVE*). Auto-play skips it next time (hold Shift while starting to see it
// again); Debug adds a button that opens the save editor (save_editor/save_editor_ui.cpp, built in: it takes the
// launcher's place until it is closed; on the handheld layout it is under Files & help). Controls
// swaps the player cards for the key and controller bindings of each player (libultraship's ControlDeck mappings).
// Renderer picks libultraship's window backend (Window.Backend.Id); it applies the next time the game starts.
// Graphics swaps the player cards for the drawing settings (resolution scale, anti-aliasing, VSync, Smooth motion,
// frame skipping when the graphics chip falls behind), with a preset for slow ones such as an Intel HD 520; they apply
// at once and are kept in stadion.cfg.json.
// Android (or PORT_LAUNCHER_HANDHELD=1) shows a handheld layout instead: the Stadium cartridge and a big PLAY, the
// Transfer Pak cards and the controls on pages of their own, everything reachable with the gamepad (D-pad or stick
// moves the focus, A presses, B goes back) as well as by touch.
#include "launcher.h"
#include "launcher_files.h"
#include "gb_cart_art.h"
#include "launcher_reliability.h"
#include "gb_jp_save.h"
#include "language_prompt.h"
#include "graphics_advisor.h"
#include "port_platform.h"
#include "Engine.h"
#include "rom_check.h"
#include "save_editor/save_editor_ui.h"
#include "pad_assign.h"
#include "enhancements/enhancements.h"
#include "restored_content.h"
#include "cheats.h"

#include <chrono>
#include <libultraship/libultraship.h>
#include <SDL3/SDL.h>
#include <imgui.h>
#include <imgui_internal.h> // BringWindowToDisplayFront
#include <libultraship/bridge/consolevariablebridge.h>
#include <libultraship/bridge/controllerbridge.h>
#include <libultraship/bridge/resourcebridge.h>
#include <ship/controller/controldeck/ControlDeck.h>
#include <ship/controller/controldevice/controller/Controller.h>
#include <ship/controller/controldevice/controller/mapping/factories/AxisDirectionMappingFactory.h>
#include <ship/controller/controldevice/controller/mapping/factories/ButtonMappingFactory.h>
#include <ship/controller/controldevice/controller/mapping/keyboard/KeyboardKeyToAxisDirectionMapping.h>
#include <ship/controller/controldevice/controller/mapping/keyboard/KeyboardKeyToButtonMapping.h>
#include <ship/window/gui/IconsFontAwesome4.h>
#include <ship/core/Context.h>
#include <ship/config/Config.h>
#include <ship/resource/ResourceManager.h>
#include <ship/resource/archive/ArchiveManager.h>
#include <ship/window/gui/GuiWindow.h>
#include <fast/Fast3dGui.h>
#include <fast/Fast3dWindow.h>

#include <algorithm>
#include <array>
#include <map>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#if defined(__ANDROID__)
#include <jni.h>
#endif
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

namespace {

namespace fs = std::filesystem;

// ---- choices, stored as CVars (gLauncher.*) -------------------------------------------------------------------------

struct GbSlot {
    bool enabled = false;
    std::string rom, save;
};

struct State {
    std::string rom, save;
    std::array<GbSlot, 4> gb;
    std::array<std::string, 3> extraRoms; // other Stadium releases beside the ROM (restored content)
    bool autoPlay = false, debug = false;
    bool smooth = false; // frame interpolation (interp.cpp)
    int aspect = 0;      // the game picture: 0 = 4:3, 1 = 16:9 (Engine.cpp, AspectSetting)
    int renderer = 0;    // the requested window backend (Fast::WindowBackend), used from the next start
};

std::string Key(const char* name) {
    return std::string("gLauncher.") + name;
}
std::string GbKey(int i, const char* name) {
    return "gLauncher.Gb" + std::to_string(i + 1) + "." + name;
}

std::string DefaultSave() {
    return Ship::Context::GetPathRelativeToAppDirectory("saves/stadium.flash");
}

// the Game Boy save next to the cartridge unless one was chosen
std::string GbSave(const GbSlot& g) {
    if (!g.save.empty() || g.rom.empty()) {
        return g.save;
    }
    return fs::path(g.rom).replace_extension(".sav").string();
}

std::array<Port::LauncherSlot, 4> PreflightSlots(const State& s) {
    std::array<Port::LauncherSlot, 4> slots;
    for (size_t i = 0; i < slots.size(); i++) slots[i] = {s.gb[i].enabled, s.gb[i].rom, GbSave(s.gb[i])};
    return slots;
}
std::string CheckText(const Port::LauncherCheck& check) {
    std::string text;
    for (const auto& e : check.errors) text += "Error: " + e + "\n\n";
    for (const auto& w : check.warnings) text += "Notice: " + w + "\n\n";
    return text.empty() ? "All selected files and save locations are ready." : text;
}
bool ReadyToPlay(const State& s) {
    const auto check = Port::CheckLauncherFiles(fs::u8path(Ship::Context::GetAppDirectoryPath()), s.save, PreflightSlots(s));
    if (check.errors.empty() && check.warnings.empty()) return true;
    const auto text = CheckText(check);
    if (!check.errors.empty()) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Check launcher settings", text.c_str(), nullptr);
        return false;
    }
    const SDL_MessageBoxButtonData buttons[] = {{SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 0, "Back"},
                                               {SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, "Play anyway"}};
    SDL_MessageBoxData box{}; box.flags = SDL_MESSAGEBOX_WARNING; box.title = "Check cartridge saves";
    box.message = text.c_str(); box.numbuttons = 2; box.buttons = buttons;
    int selected = 0;
    return SDL_ShowMessageBox(&box, &selected) && selected == 1;
}
void OpenFolder(const fs::path& path) {
    std::error_code ec; fs::create_directories(path, ec);
#if !defined(__ANDROID__)
    if (!ec) {
        std::string url = "file://";
        const auto value = Port::PathUtf8(fs::absolute(path));
#ifdef _WIN32
        url += "/";
#endif
        const char hex[] = "0123456789ABCDEF";
        for (unsigned char c : value) {
            if (c == '\\') url += '/';
            else if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                      c == '/' || c == ':' || c == '-' || c == '_' || c == '.' || c == '~') url += c;
            else { url += '%'; url += hex[c >> 4]; url += hex[c & 15]; }
        }
        if (SDL_OpenURL(url.c_str())) return;
    }
#endif
    const auto text = "Folder: " + Port::PathUtf8(path) + "\nOpen this location in your system's file browser. On Android, use your file manager's app-files view.";
    SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, "Launcher files", text.c_str(), nullptr);
}

// ---- the renderer: libultraship's window backends ------------------------------------------------------------------

// short (the launcher's button); config: libultraship's own name, as Fast3dWindow::GetWindowBackendName writes it
const char* RendererName(int id, bool config = false) {
    switch (id) {
        case Fast::FAST3D_DXGI_DX11:
            return config ? "DirectX 11" : "DX11";
        case Fast::FAST3D_SDL_OPENGL:
            return "OpenGL";
        case Fast::FAST3D_SDL_METAL:
            return "Metal";
        case Fast::FAST3D_SDL_VULKAN:
            return "Vulkan";
    }
    return "?";
}

// the backends this build has; Vulkan is listed when built in (whether a driver is installed is only checked when the
// game starts with it: without one the game starts with the default renderer)
std::vector<int> Renderers() {
    std::vector<int> ids;
    if (auto list = Port::GetWindow()->GetAvailableWindowBackends()) {
        ids = *list;
    }
#ifdef ENABLE_VULKAN
    if (std::find(ids.begin(), ids.end(), (int)Fast::FAST3D_SDL_VULKAN) == ids.end()) {
        ids.push_back(Fast::FAST3D_SDL_VULKAN);
    }
#endif
    return ids;
}

int ActiveRenderer() {
    return Port::GetWindow()->GetWindowBackend();
}

State Load() {
    State s;
    const auto directory = fs::u8path(Ship::Context::GetAppDirectoryPath());
    s.rom = Port::ResolveLauncherPath(CVarGetString(Key("Rom").c_str(), ""), directory);
    s.save = Port::ResolveLauncherPath(CVarGetString(Key("Save").c_str(), DefaultSave().c_str()), directory);
    for (int i = 0; i < 4; i++) {
        s.gb[i].enabled = CVarGetInteger(GbKey(i, "Enabled").c_str(), 0) != 0;
        s.gb[i].rom = Port::ResolveLauncherPath(CVarGetString(GbKey(i, "Rom").c_str(), ""), directory);
        s.gb[i].save = Port::ResolveLauncherPath(CVarGetString(GbKey(i, "Save").c_str(), ""), directory);
    }
    for (int i = 0; i < 3; i++) {
        const std::string key = "ExtraRom" + std::to_string(i + 1);
        s.extraRoms[i] = Port::ResolveLauncherPath(CVarGetString(Key(key.c_str()).c_str(), ""), directory);
    }
    s.autoPlay = CVarGetInteger(Key("AutoPlay").c_str(), 0) != 0;
    s.debug = CVarGetInteger(Key("Debug").c_str(), 0) != 0;
    s.smooth = CVarGetInteger("gPort.Interpolate", 0) != 0;
    s.aspect = Port::AspectSetting();
    s.renderer = CVarGetInteger(Key("Renderer").c_str(), ActiveRenderer());
    const std::vector<int> renderers = Renderers();
    if (std::find(renderers.begin(), renderers.end(), s.renderer) == renderers.end()) {
        s.renderer = ActiveRenderer();
    }
    return s;
}

void Store(const State& s) {
    const auto directory = fs::u8path(Ship::Context::GetAppDirectoryPath());
    CVarSetString(Key("Rom").c_str(), Port::StoreLauncherPath(s.rom, directory).c_str());
    CVarSetString(Key("Save").c_str(), Port::StoreLauncherPath(s.save, directory).c_str());
    for (int i = 0; i < 4; i++) {
        CVarSetInteger(GbKey(i, "Enabled").c_str(), s.gb[i].enabled ? 1 : 0);
        CVarSetString(GbKey(i, "Rom").c_str(), Port::StoreLauncherPath(s.gb[i].rom, directory).c_str());
        CVarSetString(GbKey(i, "Save").c_str(), Port::StoreLauncherPath(s.gb[i].save, directory).c_str());
    }
    for (int i = 0; i < 3; i++) {
        const std::string key = "ExtraRom" + std::to_string(i + 1);
        CVarSetString(Key(key.c_str()).c_str(), Port::StoreLauncherPath(s.extraRoms[i], directory).c_str());
    }
    CVarSetInteger(Key("AutoPlay").c_str(), s.autoPlay ? 1 : 0);
    CVarSetInteger(Key("Debug").c_str(), s.debug ? 1 : 0);
    CVarSetInteger("gPort.Interpolate", s.smooth ? 1 : 0);
    CVarSetInteger("gPort.Aspect", s.aspect);
    Port::ApplyAspect();
    // the window reads Window.Backend.Id when it starts (and writes the backend it got: the request is kept apart)
    CVarSetInteger(Key("Renderer").c_str(), s.renderer);
    auto config = Port::GetWindow()->GetContext()->GetChildren().GetFirst<Ship::Config>();
    if (config != nullptr && config->GetInt("Window.Backend.Id", -1) != s.renderer) {
        config->SetInt("Window.Backend.Id", s.renderer);
        config->SetString("Window.Backend.Name", RendererName(s.renderer, true));
        config->Save();
    }
    CVarSave();
}

void SetEnv(const char* name, const std::string& value) {
#ifdef _WIN32
    _putenv_s(name, value.c_str());
#else
    setenv(name, value.c_str(), 1);
#endif
}

std::vector<uint8_t> ReadFile(const std::string& path, size_t maxBytes = SIZE_MAX) {
    std::vector<uint8_t> d;
    std::ifstream f(fs::u8path(path), std::ios::binary);
    if (!f) {
        return d;
    }
    f.seekg(0, std::ios::end);
    size_t n = std::min((size_t)f.tellg(), maxBytes);
    f.seekg(0);
    d.resize(n);
    f.read((char*)d.data(), (std::streamsize)n);
    return d;
}

// ---- checks and cartridge information --------------------------------------------------------------------------------

static PortRomVersion sCheckedRomVersion = PORT_ROM_VERSION_COUNT; // of the file CheckRom last hashed

// "" when the file is an accepted Pokémon Stadium ROM (rom_check.h: USA or Europe) in .z64 byte order, else what is
// wrong with it
std::string CheckRom(const std::string& path) {
    if (path.empty()) {
        return "No ROM loaded";
    }
    std::vector<uint8_t> h = ReadFile(path, 0x40);
    if (h.empty()) {
        return "Cannot open the file";
    }
    if (h.size() < 0x40) {
        return "Not an N64 ROM";
    }
    if (h[0] == 0x37 && h[1] == 0x80) {
        return "Byte-swapped (.v64): use .z64";
    }
    if (h[0] == 0x40 && h[1] == 0x12) {
        return "Little-endian (.n64): use .z64";
    }
    if (h[0] != 0x80 || h[1] != 0x37) {
        return "Not an N64 ROM";
    }
    if (memcmp(h.data() + 0x20, "POKEMON STADIUM", 15) != 0) {
        return "Not Pokémon Stadium";
    }
    // the whole file: the original dump's SHA-1 (rom_check.h). Hashed once per file version (this runs every frame).
    static std::string sPath, sResult;
    static uintmax_t sSize = 0;
    static fs::file_time_type sTime;
    std::error_code ec;
    const fs::path p = fs::u8path(path);
    const uintmax_t size = fs::file_size(p, ec);
    const fs::file_time_type time = ec ? fs::file_time_type() : fs::last_write_time(p, ec);
    if (path != sPath || size != sSize || time != sTime) {
        sPath = path;
        sSize = size;
        sTime = time;
        sResult = Port::CheckRomDumpFile(path, &sCheckedRomVersion);
    }
    return sResult;
}

// the release of an extra ROM file (restored content), or PORT_ROM_VERSION_COUNT; hashed once per file version
PortRomVersion ExtraRomVersionOf(const std::string& path) {
    struct Entry {
        uintmax_t size = 0;
        fs::file_time_type time;
        PortRomVersion version = PORT_ROM_VERSION_COUNT;
    };
    static std::map<std::string, Entry> sCache;
    std::error_code ec;
    const fs::path p = fs::u8path(path);
    const uintmax_t size = fs::file_size(p, ec);
    const fs::file_time_type time = ec ? fs::file_time_type() : fs::last_write_time(p, ec);
    auto it = sCache.find(path);
    if (it == sCache.end() || it->second.size != size || it->second.time != time) {
        Entry e;
        e.size = size;
        e.time = time;
        e.version = size == Port::kRomSize ? Port::ExtraRomVersionOfSha1(Port::Sha1HexFile(path)) : PORT_ROM_VERSION_COUNT;
        it = sCache.insert_or_assign(path, e).first;
    }
    return it->second.version;
}

// "Pokémon Stadium (USA 1.0)" etc. for a ROM CheckRom accepted
std::string RomLabel() {
    return sCheckedRomVersion == PORT_ROM_VERSION_COUNT ? std::string("Pokémon Stadium (USA)")
                                                        : std::string("Pokémon Stadium (") +
                                                              Port::RomVersionName(sCheckedRomVersion) + ")";
}

struct CartInfo {
    std::string kind;  // "yellow" | "red" | "blue" | "green" | "" : picks the cartridge colour
    std::string label; // e.g. "Pokémon Gelb"
    std::string trainer, trainerId; // from the save, when its main-data checksum is right
};

const char* Gen1Char(uint8_t b, char* buf) {
    if (b >= 0x80 && b <= 0x99) { buf[0] = (char)('A' + (b - 0x80)); buf[1] = 0; return buf; }
    if (b >= 0xA0 && b <= 0xB9) { buf[0] = (char)('a' + (b - 0xA0)); buf[1] = 0; return buf; }
    if (b >= 0xF6) { buf[0] = (char)('0' + (b - 0xF6)); buf[1] = 0; return buf; }
    switch (b) { // German charmap extras
        case 0x7F: return " ";
        case 0xC0: return "Ä";
        case 0xC1: return "Ö";
        case 0xC2: return "Ü";
        case 0xC3: return "ä";
        case 0xC4: return "ö";
        case 0xC5: return "ü";
        default: return "";
    }
}

// as Launcher.swift's inspectCart
CartInfo InspectCart(const std::string& rom, const std::string& save) {
    CartInfo info;
    std::vector<uint8_t> r = ReadFile(rom, 0x150);
    if (r.size() < 0x150) {
        info.label = rom.empty() ? "" : "Not a Game Boy ROM";
        return info;
    }
    std::string title;
    for (int i = 0x134; i < 0x144; i++) {
        title += (r[i] < 0x20 || r[i] > 0x7E) ? ' ' : (char)r[i];
    }
    bool german = rom.find("Germany") != std::string::npos || rom.find("(G)") != std::string::npos;
    if (title.find("YEL") != std::string::npos || title.find("GELB") != std::string::npos) {
        info.kind = "yellow";
        info.label = german ? "Pokémon Gelb" : "Pokémon Yellow";
    } else if (title.find("RED") != std::string::npos || title.find("ROT") != std::string::npos) {
        info.kind = "red";
        info.label = german ? "Pokémon Rot" : "Pokémon Red";
    } else if (title.find("BLUE") != std::string::npos || title.find("BLAU") != std::string::npos) {
        info.kind = "blue";
        info.label = german ? "Pokémon Blau" : "Pokémon Blue";
    } else if (title.find("GREEN") != std::string::npos) {
        info.kind = "green";
        info.label = "Pokémon Green";
    } else {
        size_t end = title.find_last_not_of(' ');
        info.label = end == std::string::npos ? "Unknown cartridge" : title.substr(0, end + 1);
    }
    std::vector<uint8_t> s = ReadFile(save);
    if (Port::IsJapaneseGen1Rom(r.data(), r.size())) { // Japanese layout, names in kana: shown in romaji
        info.label += " (Japan)";
        std::string name;
        unsigned id = 0;
        if (Port::JapaneseSaveTrainer(s.data(), s.size(), name, id)) {
            char text[8];
            snprintf(text, sizeof text, "%05u", id);
            info.trainer = name;
            info.trainerId = text;
        }
    } else if (s.size() >= 0x3524) {
        uint32_t sum = 0;
        for (int i = 0x2598; i <= 0x3522; i++) {
            sum += s[i];
        }
        if ((uint8_t)~sum == s[0x3523]) {
            char buf[2];
            for (int i = 0x2598; i <= 0x25A2 && s[i] != 0x50 && s[i] != 0; i++) {
                info.trainer += Gen1Char(s[i], buf);
            }
            char id[8];
            snprintf(id, sizeof id, "%05d", (s[0x2605] << 8) | s[0x2606]);
            info.trainerId = id;
        }
    }
    return info;
}

// the cartridge's title Pokémon, decoded from the ROM (gb_cart_art.h); read again only when the file changes
const Port::GbCartArt& CartArt(const std::string& rom) {
    struct Entry {
        uintmax_t size = 0;
        fs::file_time_type time;
        Port::GbCartArt art;
    };
    static std::vector<std::pair<std::string, Entry>> sCache; // one per player slot in practice
    std::error_code ec;
    const fs::path p = fs::u8path(rom);
    const uintmax_t size = rom.empty() ? 0 : fs::file_size(p, ec);
    const fs::file_time_type time = ec || rom.empty() ? fs::file_time_type() : fs::last_write_time(p, ec);
    for (auto& [path, e] : sCache) {
        if (path == rom) {
            if (e.size != size || e.time != time) {
                e = Entry{ size, time, {} };
                if (size > 0 && size <= 8u << 20) Port::DecodeGbCartArt(ReadFile(rom), e.art);
            }
            return e.art;
        }
    }
    if (sCache.size() >= 8) sCache.erase(sCache.begin());
    Entry e{ size, time, {} };
    if (size > 0 && size <= 8u << 20) Port::DecodeGbCartArt(ReadFile(rom), e.art);
    sCache.emplace_back(rom, std::move(e));
    return sCache.back().second.art;
}

std::string FileName(const std::string& path) {
    return path.empty() ? std::string("-") : fs::u8path(path).filename().string();
}

// ---- native file dialogs (SDL); they report back through a callback, possibly on another thread ----------------------

std::mutex gPickLock;
std::string* gPickTarget = nullptr;
std::string gPickResult, gPickError;
bool gPickDone = false;
bool gPickStadiumSave = false;
std::string gPickExportSource;

#if defined(__ANDROID__)
// Android's file picker returns content:// URIs, which the game's file functions cannot open: copy the picked file into
// the app's files (a separate imported/pick-N/<name> for each selection) and use that. The name comes from the URI's last part, e.g.
// ".../document/primary%3ADownload%2FPokemon%20Stadium.z64" -> "Pokemon Stadium.z64".
// the picked file's name as the file picker shows it (StadionActivity.displayName); "" if Android does not say
std::string ContentDisplayName(const std::string& uri) {
    auto* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
    auto activity = static_cast<jobject>(SDL_GetAndroidActivity());
    if (env == nullptr || activity == nullptr) return "";
    std::string name;
    jclass cls = env->GetObjectClass(activity);
    jmethodID method = env->GetMethodID(cls, "displayName", "(Ljava/lang/String;)Ljava/lang/String;");
    if (method != nullptr) {
        jstring juri = env->NewStringUTF(uri.c_str());
        auto result = static_cast<jstring>(env->CallObjectMethod(activity, method, juri));
        if (result != nullptr) {
            if (const char* chars = env->GetStringUTFChars(result, nullptr)) {
                name = chars;
                env->ReleaseStringUTFChars(result, chars);
            }
            env->DeleteLocalRef(result);
        }
        env->DeleteLocalRef(juri);
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(cls);
    env->DeleteLocalRef(activity);
    return name.find('/') == std::string::npos ? name : "";
}

std::string ImportPicked(const std::string& uri, std::string& error) {
    if (uri.rfind("content://", 0) != 0) {
        return uri;
    }
    std::string decoded;
    for (size_t i = 0; i < uri.size(); i++) {
        if (uri[i] == '%' && i + 2 < uri.size()) {
            decoded += (char)strtol(uri.substr(i + 1, 2).c_str(), nullptr, 16);
            i += 2;
        } else {
            decoded += uri[i];
        }
    }
    // the link's last part, unless Android knows the name (the Downloads folder's links end in a number)
    std::string name = ContentDisplayName(uri);
    if (name.empty()) name = decoded.substr(decoded.find_last_of("/:") + 1);
    if (name.empty() || name == "." || name == "..") name = "picked";
    std::error_code ec;
    const auto root = fs::u8path(Ship::Context::GetPathRelativeToAppDirectory("imported"));
    fs::create_directories(root, ec);
    if (ec) { error = "Cannot create the app's imported-files folder."; return ""; }
    fs::path dir;
    for (int n = 1; n <= 10000; n++) {
        const auto candidate = root / ("pick-" + std::to_string(n));
        if (fs::create_directory(candidate, ec)) { dir = candidate; break; }
        if (ec) break;
    }
    if (dir.empty()) { error = "Cannot create a separate copy of the selected file."; return ""; }
    const auto destination = dir / fs::u8path(name);
    const std::string dst = Port::PathUtf8(destination);
    SDL_IOStream* in = SDL_IOFromFile(uri.c_str(), "rb");
    SDL_IOStream* out = in != nullptr ? SDL_IOFromFile(dst.c_str(), "wb") : nullptr;
    bool copied = in != nullptr && out != nullptr;
    if (copied) {
        char chunk[65536];
        size_t n;
        while ((n = SDL_ReadIO(in, chunk, sizeof chunk)) > 0) {
            if (SDL_WriteIO(out, chunk, n) != n) { copied = false; break; }
        }
        copied = copied && SDL_GetIOStatus(in) == SDL_IO_STATUS_EOF;
    }
    if (out != nullptr && !SDL_CloseIO(out)) copied = false;
    if (in != nullptr) SDL_CloseIO(in);
    if (!copied) {
        fs::remove(destination, ec);
        fs::remove(dir, ec);
        error = "Could not copy the complete selected file into the app's files.";
        return "";
    }
    return dst;
}
#endif

void PickCallback(void*, const char* const* files, int) {
    std::string picked = files != nullptr && files[0] != nullptr ? files[0] : "";
    std::string error;
#if defined(__ANDROID__)
    picked = ImportPicked(picked, error);
#endif
    std::lock_guard<std::mutex> g(gPickLock);
    gPickResult = picked;
    gPickError = error;
    gPickDone = true;
}

SDL_Window* MainWindow() {
    int count = 0;
    SDL_Window* w = nullptr;
    if (SDL_Window** ws = SDL_GetWindows(&count)) {
        if (count > 0) {
            w = ws[0];
        }
        SDL_free(ws);
    }
    return w;
}

void Pick(std::string* target, bool save, const SDL_DialogFileFilter* filters, int nfilters,
          const std::string& suggested = "", bool stadiumSave = false) {
    {
        std::lock_guard<std::mutex> g(gPickLock);
        if (gPickTarget != nullptr || !gPickExportSource.empty()) {
            return; // one dialog at a time
        }
        gPickTarget = target;
        gPickDone = false;
        gPickError.clear();
        gPickStadiumSave = stadiumSave;
    }
    std::string start = !target->empty() ? *target : suggested;
#if defined(__ANDROID__)
    save = false; // saves stay in the app's files: "Change" imports an existing one (ImportPicked)
#endif
    if (save) {
        SDL_ShowSaveFileDialog(PickCallback, nullptr, MainWindow(), filters, nfilters, start.empty() ? nullptr : start.c_str());
    } else {
        std::string dir = start.empty() ? "" : fs::u8path(start).parent_path().string();
        SDL_ShowOpenFileDialog(PickCallback, nullptr, MainWindow(), filters, nfilters, dir.empty() ? nullptr : dir.c_str(),
                               false);
    }
}

// a dialog that finished since the last frame: store its file
bool ApplyPick() {
    std::lock_guard<std::mutex> g(gPickLock);
    if (!gPickExportSource.empty() && gPickDone) {
        if (!gPickError.empty())
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Could not export document", gPickError.c_str(), MainWindow());
        else if (!gPickResult.empty())
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, "Export complete", "The document was saved to the selected location. The local copy and active save were kept.", MainWindow());
        gPickExportSource.clear();
        return false;
    }
    if (gPickTarget == nullptr || !gPickDone) {
        return false;
    }
    if (!gPickError.empty()) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Could not import selected file", gPickError.c_str(), MainWindow());
    } else if (!gPickResult.empty()) {
        if (gPickStadiumSave) {
            std::string imported, error;
            if (Port::ImportStadiumSave(fs::u8path(gPickResult), fs::u8path(Ship::Context::GetAppDirectoryPath()),
                                       imported, error)) {
                *gPickTarget = imported;
            } else {
                SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Could not import Stadium save", error.c_str(), MainWindow());
            }
        } else {
            *gPickTarget = gPickResult;
        }
    }
    gPickTarget = nullptr;
    return true;
}

const SDL_DialogFileFilter kRomFilter[] = { { "N64 ROM (.z64)", "z64" }, { "All files", "*" } };
const SDL_DialogFileFilter kSaveFilter[] = { { "N64 cartridge save", "flash;fla;sra;sav;bin" }, { "All files", "*" } };
const SDL_DialogFileFilter kGbRomFilter[] = { { "Game Boy ROM", "gb;gbc" }, { "All files", "*" } };
const SDL_DialogFileFilter kGbSaveFilter[] = { { "Game Boy save (.sav)", "sav" }, { "All files", "*" } };

// Android's app-files directory is restricted in system file browsers. Export through the
// Storage Access Framework rather than requiring broad storage permissions or a share provider.
#if defined(__ANDROID__)
void ExportPicked(void*, const char* const* files, int) {
    std::string source;
    { std::lock_guard<std::mutex> guard(gPickLock); source = gPickExportSource; }
    std::string result, error;
    if (files == nullptr) {
        error = "Could not open the system Save as picker. The local export was kept.";
    } else if (files[0] != nullptr) {
        std::ifstream input(fs::u8path(source), std::ios::binary | std::ios::ate);
        const auto length = input ? input.tellg() : std::streampos(-1);
        std::vector<uint8_t> data;
        bool readable = length > 0 && length <= 1024 * 1024;
        if (readable) {
            data.resize(static_cast<size_t>(length)); input.seekg(0);
            readable = bool(input.read(reinterpret_cast<char*>(data.data()), data.size()));
        }
        SDL_IOStream* output = readable ? SDL_IOFromFile(files[0], "wb") : nullptr;
        bool ok = output != nullptr && SDL_WriteIO(output, data.data(), data.size()) == data.size();
        if (output != nullptr && !SDL_CloseIO(output)) ok = false;
        if (ok) result = files[0];
        else error = "The selected document could not be completely written; it may be incomplete. The local export and active save were kept. Try another location.";
    }
    std::lock_guard<std::mutex> guard(gPickLock);
    gPickError = error; gPickResult = result; gPickDone = true;
}
#endif
void OfferExport(const std::string& path) {
#if defined(__ANDROID__)
    bool busy;
    {
        std::lock_guard<std::mutex> guard(gPickLock);
        busy = gPickTarget != nullptr || !gPickExportSource.empty();
        if (!busy) { gPickExportSource = path; gPickResult.clear(); gPickError.clear(); gPickDone = false; }
    }
    if (busy) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, "Export saved locally", "Close the existing file picker before exporting another document. The local export was kept.", MainWindow());
        return;
    }
    static const SDL_DialogFileFilter saveFilter[] = {{"N64 save (.fla)", "fla"}};
    static const SDL_DialogFileFilter reportFilter[] = {{"Diagnostic report (.txt)", "txt"}};
    const bool report = fs::u8path(path).extension() == ".txt";
    SDL_ShowSaveFileDialog(ExportPicked, nullptr, MainWindow(), report ? reportFilter : saveFilter, 1, path.c_str());
#else
    (void)path;
#endif
}

// ---- save editor (debug option) --------------------------------------------------------------------------------------

std::string gEditorStatus;
Port::SaveEditor gSaveEditor; // the editor, drawn in place of the launcher's panels while it is open

// Opens the save editor on the Stadium save, with the Game Boy saves of the Transfer Paks that are on; gbSlot: the
// player card whose cartridge to show first (-1: the overview).
void OpenSaveEditor(const State& s, int gbSlot = -1) {
    std::error_code ec;
    if (s.save.empty() || !fs::exists(fs::u8path(s.save), ec)) { // a new install: the game writes the save when it starts
        gEditorStatus = "No save yet: start the game once";
        return;
    }
    std::vector<Port::SaveEditorGb> gbs;
    for (int i = 0; i < 4; i++) {
        const GbSlot& g = s.gb[i];
        const bool shown = (g.enabled && !g.rom.empty()) || i == gbSlot;
        gbs.push_back({ "Player " + std::to_string(i + 1), shown ? GbSave(g) : "", g.rom });
    }
    std::string error;
    if (gSaveEditor.Open(s.save, gbs, gbSlot, &error)) {
        gEditorStatus.clear();
    } else {
        gEditorStatus = "Cannot open the save: " + error;
        SDL_Log("save editor: %s", gEditorStatus.c_str());
    }
}

// ---- look: Launcher.swift's Theme and fonts --------------------------------------------------------------------------

ImU32 Hex(uint32_t rgb, float a = 1.0f) {
    return IM_COL32((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF, (int)(a * 255));
}
ImVec4 HexV(uint32_t rgb) {
    return ImGui::ColorConvertU32ToFloat4(Hex(rgb));
}
namespace Theme {
constexpr uint32_t window = 0x12161D, card = 0x1A1F27, cardBorder = 0x2A313C, text = 0xE6E9EE, dim = 0x8B95A3,
                   green = 0x2EA043, red = 0xE5484D, button = 0x2A313C, buttonHover = 0x353D4A;
constexpr uint32_t players[4] = { 0xF0B429, 0xE5484D, 0x3B82F6, 0x8E7FD3 };
} // namespace Theme

// ImGui's built-in font in the sizes the design uses; no external font files needed
struct Fonts {
    ImFont* body = nullptr;  // 13
    ImFont* small = nullptr; // 11
    ImFont* game = nullptr;  // 16
    ImFont* title = nullptr; // 20
    ImFont* play = nullptr;  // 32
} gFonts;
// ImGui 1.91 rasterizes its atlas once. Keep a small bank of native pixel
// sizes so a resized window can switch fonts without rebuilding GPU textures.
struct FontSet {
    float rasterScale;
    Fonts fonts;
};
std::vector<FontSet> gFontSets;

// The fonts for text beyond ImGui's built-in Latin-1 (the language prompt, language_prompt.h): hippodrome-utils' Pop,
// then Unifont for anything Pop lacks (assets/font there, packed into pokestadium.o2r as fonts/). Only while the
// prompt can still be due, only port.csv's characters in the system's and the ROM's languages, and only into the body
// size the prompt uses: that keeps the atlas at its usual 2048x2048 (all languages in two sizes doubled it).
struct ExtraFont {
    std::vector<char> data;
};
ExtraFont gPopFont, gUnifont;
ImVector<ImWchar> gExtraRanges;

bool LoadExtraFont(ExtraFont& font, const char* path) {
    auto rm = ResourceGetResourceManager();
    if (rm == nullptr || rm->GetArchiveManager() == nullptr) {
        return false;
    }
    auto file = rm->GetArchiveManager()->LoadFile(path);
    if (!file || !file->Buffer || file->Buffer->empty()) {
        SDL_Log("[launcher] %s is not in pokestadium.o2r", path);
        return false;
    }
    font.data.assign(file->Buffer->begin(), file->Buffer->end());
    return true;
}

void LoadFonts(const State& s) {
    ImGuiIO& io = ImGui::GetIO();
    bool extra = false;
    if (Port::LanguagePromptPossible()) {
        const bool pop = LoadExtraFont(gPopFont, "fonts/pop_subset.ttf");
        const bool uni = LoadExtraFont(gUnifont, "fonts/unifont_subset.otf");
        std::vector<std::string> langs = { Port::SystemLanguage(), Port::RomLanguage(s.rom) };
        if (langs[1].empty()) { // no ROM chosen yet: any official one
            for (const char* code : Port::kLanguageCodes) {
                if (Port::IsOfficialLanguage(code)) langs.push_back(code);
            }
        }
        ImFontGlyphRangesBuilder builder;
        builder.AddText(Port::PortTextCharacters(langs).c_str());
        builder.BuildRanges(&gExtraRanges);
        extra = (pop || uni) && !gExtraRanges.empty();
    }
    auto merge = [&](ExtraFont& font, float pixels) {
        if (font.data.empty()) return;
        ImFontConfig cfg;
        cfg.MergeMode = true;
        cfg.FontDataOwnedByAtlas = false; // (gPopFont / gUnifont keep the bytes)
        cfg.PixelSnapH = true;
        io.Fonts->AddFontFromMemoryTTF(font.data.data(), (int)font.data.size(), pixels, &cfg, gExtraRanges.Data);
    };
    auto add = [&](float size, float rasterScale, bool withExtra = false) {
        ImFontConfig cfg;
        cfg.SizePixels = size * rasterScale;
        ImFont* font = io.Fonts->AddFontDefault(&cfg);
        if (withExtra && extra) {
            // the built-in font's glyphs win (merged fonts only add what it lacks): Latin keeps its look
            merge(gPopFont, size * rasterScale);
            merge(gUnifont, size * rasterScale);
        }
        font->Scale = 1.0f / rasterScale;
        return font;
    };
    // The game size also draws the summary bars' cards and the trainer memory screen (Port::CardFont). The built-in
    // font draws Latin-1 except '-', which its 16 px raster leaves blank (a one-pixel stroke lost when rasterized:
    // the cards' unknown moves and Speed ranges lost their dashes). The game text's own font, Unifont or Pop
    // (gPort.TextFont 1, as text_lookup.cpp), draws '-' and every other character the built-in one lacks: ♀ / ♂ and
    // the port.csv text of the system's and the ROM's languages.
    static const ImWchar kGameLatin[] = { 0x0020, 0x002C, 0x002E, 0x00FF, 0 };
    ExtraFont& gameFallback = (CVarGetInteger("gPort.TextFont", 0) == 1) ? gPopFont : gUnifont;
    if (gameFallback.data.empty()) {
        LoadExtraFont(gameFallback, &gameFallback == &gPopFont ? "fonts/pop_subset.ttf" : "fonts/unifont_subset.otf");
    }
    static ImVector<ImWchar> gameRanges;
    if (gameRanges.empty()) {
        ImFontGlyphRangesBuilder builder;
        builder.AddChar(0x2D);
        builder.AddChar(0x2640);
        builder.AddChar(0x2642);
        builder.AddText(Port::PortTextCharacters({ Port::SystemLanguage(), Port::RomLanguage(s.rom) }).c_str());
        builder.BuildRanges(&gameRanges);
    }
    auto addGame = [&](float rasterScale) {
        ImFontConfig cfg;
        cfg.SizePixels = 16 * rasterScale;
        cfg.GlyphRanges = kGameLatin;
        ImFont* font = io.Fonts->AddFontDefault(&cfg);
        if (!gameFallback.data.empty()) {
            ImFontConfig merge;
            merge.MergeMode = true;
            merge.FontDataOwnedByAtlas = false;
            merge.PixelSnapH = true;
            io.Fonts->AddFontFromMemoryTTF(gameFallback.data.data(), (int)gameFallback.data.size(), 16 * rasterScale,
                                           &merge, gameRanges.Data);
        }
        font->Scale = 1.0f / rasterScale;
        return font;
    };
    for (float scale : {0.625f, 0.75f, 1.0f, 1.25f, 1.5f, 2.0f, 2.5f, 3.0f}) {
        gFontSets.push_back({scale, {add(13, scale, true), add(11, scale), addGame(scale),
                                    add(20, scale), add(32, scale)}});
    }
}


// the N64 and app pictures (tools/launcher/assets, packed into stadion.o2r); Game Boy cartridges are drawn by
// Cartridge() from the ROM
ImTextureID Picture(Fast::Fast3dGui* gui, const char* name) {
    if (gui == nullptr) {
        return nullptr;
    }
    std::string key = std::string("launcher_") + name;
    if (!gui->HasTextureByName(key)) {
        try {
            gui->LoadTextureFromRawImage(key, std::string("textures/launcher/") + name + ".png");
        } catch (...) {
            return nullptr;
        }
    }
    return gui->GetTextureByName(key);
}

// ---- controls: libultraship's ControlDeck mappings (gControllers.* in stadion.cfg.json) --------------------------

// one N64 input: a button, or a direction of the stick (button == 0)
struct Input {
    const char* name;
    CONTROLLERBUTTONS_T button;
    Ship::Direction dir;
};
const Input kInputs[] = {
    { "A", BTN_A, Ship::UP },           { "B", BTN_B, Ship::UP },
    { "Z", BTN_Z, Ship::UP },           { "Start", BTN_START, Ship::UP },
    { "L", BTN_L, Ship::UP },           { "R", BTN_R, Ship::UP },
    { "D-Pad Up", BTN_DUP, Ship::UP },  { "D-Pad Down", BTN_DDOWN, Ship::UP },
    { "D-Pad Left", BTN_DLEFT, Ship::UP }, { "D-Pad Right", BTN_DRIGHT, Ship::UP },
    { "C Up", BTN_CUP, Ship::UP },      { "C Down", BTN_CDOWN, Ship::UP },
    { "C Left", BTN_CLEFT, Ship::UP },  { "C Right", BTN_CRIGHT, Ship::UP },
    { "Stick Up", 0, Ship::UP },        { "Stick Down", 0, Ship::DOWN },
    { "Stick Left", 0, Ship::LEFT },    { "Stick Right", 0, Ship::RIGHT },
};
constexpr int kInputCount = sizeof(kInputs) / sizeof(kInputs[0]);

struct Binding {
    std::string id, name;
    bool pad; // a controller binding (else keyboard or mouse)
};

std::shared_ptr<Ship::Controller> PortController(int port) {
    auto deck = ControllerGetControlDeck();
    return deck ? deck->GetControllerByPort((uint8_t)port) : nullptr;
}

// libultraship's names use Font Awesome arrows, which the launcher's font does not have
std::string InputName(std::string s) {
    const std::pair<const char*, const char*> words[] = {
        { ICON_FA_ARROW_UP, "Up" }, { ICON_FA_ARROW_DOWN, "Down" }, { ICON_FA_ARROW_LEFT, "Left" },
        { ICON_FA_ARROW_RIGHT, "Right" }, { ICON_FA_BARS, "Start" }, { ICON_FA_PLUS, "+" },
        { ICON_FA_MINUS, "-" }, { "Left Stick", "LS" }, { "Right Stick", "RS" },
    };
    for (auto [from, to] : words) {
        for (size_t at; (at = s.find(from)) != std::string::npos;) {
            s.replace(at, strlen(from), to);
        }
    }
    return s;
}

std::vector<Binding> Bindings(int port, const Input& in) {
    std::vector<Binding> list;
    auto c = PortController(port);
    if (c == nullptr) {
        return list;
    }
    auto add = [&](const std::string& id, const auto& m) {
        const bool pad = m->GetPhysicalDeviceType() == Ship::PhysicalDeviceType::SDLGamepad;
        std::string name = InputName(m->GetPhysicalInputName());
        if (pad) { // as the player's controller labels it ("Cross", "L1"; "D-Pad Up" and sticks stay)
            const size_t sp = name.find(' ');
            const std::string head = name.substr(0, sp), label = Port::PadInputLabel(port, head);
            if (label != head) name = label + (sp == std::string::npos ? "" : name.substr(sp));
        }
        list.push_back({ id, name, pad });
    };
    if (in.button != 0) {
        for (auto& [id, m] : c->GetButton(in.button)->GetAllButtonMappings()) add(id, m);
    } else {
        for (auto& [id, m] : c->GetLeftStick()->GetAllAxisDirectionMappingByDirection(in.dir)) add(id, m);
    }
    // keyboard first, then the controller; stable order (the mappings live in unordered maps)
    std::sort(list.begin(), list.end(),
              [](const Binding& a, const Binding& b) { return a.pad != b.pad ? b.pad : a.id < b.id; });
    return list;
}

void RemoveBinding(int port, const Input& in, const std::string& id) {
    auto c = PortController(port);
    if (c == nullptr) {
        return;
    }
    if (in.button != 0) {
        c->GetButton(in.button)->ClearButtonMapping(id);
    } else {
        c->GetLeftStick()->ClearAxisDirectionMapping(in.dir, id);
    }
    CVarSave();
}

// Binds the key or controller input held right now to `in` (replacing binding `replaceId`, when set) and returns true
// when one is held; with save false it only reports that, for waiting until the inputs are released. Keyboard keys
// come from the window's last key-down scancode, controller buttons and axes from libultraship's factories (they poll
// SDL).
bool CaptureBinding(int port, const Input& in, const std::string& replaceId,
                    const std::shared_ptr<Ship::Window>& window, bool save) {
    auto deck = ControllerGetControlDeck();
    auto c = PortController(port);
    auto cvars = CVarGetConsoleVariable();
    if (deck == nullptr || c == nullptr || cvars == nullptr) {
        return false;
    }
    int32_t scancode = window->GetLastScancode();
    if (scancode == Ship::KbScancode::LUS_KB_ESCAPE) {
        return true; // Esc cancels (the launcher window handles it)
    }
    auto key = (Ship::KbScancode)scancode;
    bool isKey = scancode > 0;
    if (in.button != 0) {
        std::shared_ptr<Ship::ControllerButtonMapping> m =
            isKey ? std::make_shared<Ship::KeyboardKeyToButtonMapping>(port, in.button, key, deck, window, cvars)
                  : Ship::ButtonMappingFactory::CreateButtonMappingFromSDLInput(port, in.button, cvars, deck);
        if (m == nullptr || !save) {
            return m != nullptr;
        }
        auto button = c->GetButton(in.button);
        if (!replaceId.empty() && replaceId != m->GetButtonMappingId()) {
            button->ClearButtonMapping(replaceId);
        }
        button->AddButtonMapping(m);
        m->SaveToConfig();
        button->SaveButtonMappingIdsToConfig();
    } else {
        std::shared_ptr<Ship::ControllerAxisDirectionMapping> m =
            isKey ? std::make_shared<Ship::KeyboardKeyToAxisDirectionMapping>(port, Ship::LEFT_STICK, in.dir, key,
                                                                              deck, window, cvars)
                  : Ship::AxisDirectionMappingFactory::CreateAxisDirectionMappingFromSDLInput(port, Ship::LEFT_STICK,
                                                                                              in.dir, cvars, deck);
        if (m == nullptr || !save) {
            return m != nullptr;
        }
        auto stick = c->GetLeftStick();
        if (!replaceId.empty() && replaceId != m->GetAxisDirectionMappingId()) {
            stick->ClearAxisDirectionMapping(in.dir, replaceId);
        }
        stick->AddAxisDirectionMapping(in.dir, m);
        m->SaveToConfig();
        stick->SaveAxisDirectionMappingIdsToConfig();
    }
    CVarSetInteger(("gControllers.Port" + std::to_string(port + 1) + ".HasConfig").c_str(), 1);
    CVarSave();
    return true;
}

// the defaults (Engine.cpp, the same as pokemonStadiumRecomp's): keyboard and controller for player 1, the controller
// only for the others
void ResetBindings(int port) {
    auto c = PortController(port);
    if (c == nullptr) {
        return;
    }
    c->ClearAllMappings();
    if (port == 0) {
        c->AddDefaultMappings(Ship::PhysicalDeviceType::Keyboard);
    }
    c->AddDefaultMappings(Ship::PhysicalDeviceType::SDLGamepad);
    CVarSave();
}

// ---- the launcher window ---------------------------------------------------------------------------------------------

constexpr float kDesktopW = 1060, kH = 556; // the design size (the simpler macOS Launcher.swift stays 960 wide)
constexpr float kHandheldW = 960;           // the handheld layout's design width
constexpr float kHandheldH = 540;   // the handheld layout's design height (16:9, the Thor's and most phones' shape)

bool Handheld() {
#if defined(__ANDROID__)
    return true;
#else
    static const bool on = getenv("PORT_LAUNCHER_HANDHELD") != nullptr;
    return on;
#endif
}

float DesignW() {
    return Handheld() ? kHandheldW : kDesktopW;
}

// The gamepads' navigation inputs (all connected pads; the left stick counts as the D-pad), plus the keyboard's.
struct NavInput {
    bool up = false, down = false, left = false, right = false, accept = false, back = false;
};

NavInput ReadNavInput() {
    NavInput in;
    int n = 0;
    if (SDL_JoystickID* ids = SDL_GetGamepads(&n)) {
        for (int i = 0; i < n; i++) {
            SDL_Gamepad* g = SDL_GetGamepadFromID(ids[i]);
            if (g == nullptr) {
                g = SDL_OpenGamepad(ids[i]); // stays open (libultraship's deck opens them too)
            }
            if (g == nullptr) {
                continue;
            }
            const int x = SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTX), y = SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTY);
            in.up |= SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_DPAD_UP) || y < -20000;
            in.down |= SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_DPAD_DOWN) || y > 20000;
            in.left |= SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_DPAD_LEFT) || x < -20000;
            in.right |= SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_DPAD_RIGHT) || x > 20000;
            in.accept |= SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_SOUTH) || SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_START);
            in.back |= SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_EAST);
        }
        SDL_free(ids);
    }
    in.up |= ImGui::IsKeyDown(ImGuiKey_UpArrow);
    in.down |= ImGui::IsKeyDown(ImGuiKey_DownArrow);
    in.left |= ImGui::IsKeyDown(ImGuiKey_LeftArrow);
    in.right |= ImGui::IsKeyDown(ImGuiKey_RightArrow);
    in.accept |= ImGui::IsKeyDown(ImGuiKey_Enter) || ImGui::IsKeyDown(ImGuiKey_Space);
    in.back |= ImGui::IsKeyDown(ImGuiKey_Escape) || ImGui::IsKeyDown(ImGuiKey_AppBack); // (Android's back button)
    return in;
}

class LauncherWindow : public Ship::GuiWindow {
  public:
    LauncherWindow(State* state, bool* play, bool* quit, bool* restart, Fast::Fast3dGui* gui, std::shared_ptr<Ship::Window> window)
        : GuiWindow("gLauncherWindowOpen", "stadion Launcher", ImVec2(DesignW(), kH)), mState(state), mPlay(play),
          mQuit(quit), mRestart(restart), mGui(gui), mWindow(std::move(window)) {
        // requested before, but the game started with another one: that renderer could not start here
        mRendererFailed = state->renderer != ActiveRenderer() ? state->renderer : 0;
    }

    void Draw() override {
        // The launcher does its own scaling (mScale, the font sets). libultraship doubles ImGui's sizes and fonts on
        // Android for its own menus (Gui.cpp: ScaleAllSizes(2), FontGlobalScale = 2); on top of mScale that drew every
        // label twice too large for its button. Undo it for the launcher's frame and put it back after.
        ImGuiIO& io = ImGui::GetIO();
        ImGuiStyle& style = ImGui::GetStyle();
        const float globalScale = io.FontGlobalScale;
        const ImGuiStyle savedStyle = style;
        if (globalScale != 1.0f) {
            style.ScaleAllSizes(1.0f / globalScale);
            io.FontGlobalScale = 1.0f;
        }
        DrawLauncher();
        if (globalScale != 1.0f) {
            io.FontGlobalScale = globalScale;
            style = savedStyle;
        }
    }

    void DrawLauncher() {
        Port::UpdatePadAssignment(); // (a controller connected or disconnected: each its own player)
        ImGuiViewport* vp = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(vp->Pos);
        ImGui::SetNextWindowSize(vp->Size);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
        ImGui::PushStyleColor(ImGuiCol_WindowBg, HexV(Theme::window));
        ImGui::Begin("##launcher", nullptr,
                     ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                         ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollWithMouse);
        // above libultraship's game view window ("Main Game"), which would otherwise cover it (and take the mouse)
        ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
        // the 1060x556 design (960x540 handheld), scaled to the window and centred
        const float designH = Handheld() ? kHandheldH : kH;
        mScale = std::min(vp->Size.x / DesignW(), vp->Size.y / designH);
        mOrigin = ImVec2(vp->Pos.x + (vp->Size.x - DesignW() * mScale) / 2, vp->Pos.y + (vp->Size.y - designH * mScale) / 2);
        mPixelDensity = 1.0f;
        if (SDL_Window* sdl = MainWindow()) {
            mPixelDensity = std::max(1.0f, SDL_GetWindowPixelDensity(sdl));
        }
        const float target = std::max(0.01f, mScale * mPixelDensity);
        if (!gFontSets.empty()) {
            const auto nearest = std::min_element(gFontSets.begin(), gFontSets.end(), [target](const FontSet& a, const FontSet& b) {
                return std::abs(std::log(a.rasterScale / target)) < std::abs(std::log(b.rasterScale / target));
            });
            gFonts = nearest->fonts;
        }
        if (gFonts.body) ImGui::PushFont(gFonts.body);
        ImGui::PushStyleColor(ImGuiCol_Text, HexV(Theme::text));
        ImGui::PushStyleColor(ImGuiCol_Button, HexV(Theme::button));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, HexV(Theme::buttonHover));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, HexV(Theme::cardBorder));
        ImGui::PushStyleColor(ImGuiCol_FrameBg, HexV(Theme::button));
        ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, HexV(Theme::buttonHover));
        ImGui::PushStyleColor(ImGuiCol_CheckMark, HexV(Theme::text));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5 * mScale);
        DrawElement();
        ImGui::PopStyleVar();
        ImGui::PopStyleColor(7);
        if (gFonts.body) ImGui::PopFont();
        ImGui::End();
        ImGui::PopStyleColor();
        ImGui::PopStyleVar(2);
    }

  protected:
    void UpdateElement() override {
    }

    // the Recommended settings for this machine, worked out again when the game window's size or shape changes
    const Port::GraphicsPick& Recommended() {
        if (!mGpuKnown) {
            mGpu = Port::QueryGpuFacts();
            mGpuKnown = true;
        }
        mPick = Port::RecommendedGraphics();
        return mPick;
    }
    // A new configuration starts with the Recommended settings of this machine (Engine.cpp marks it): set them the
    // first time the launcher is up, when the renderer can say which graphics chip it has.
    void ApplyFirstRunGraphics() {
        if (CVarGetInteger("gPort.Graphics.TunePending", 0) == 0) return;
        CVarClear("gPort.Graphics.TunePending");
        const Port::GraphicsPick& pick = Recommended();
        SetResolution({ pick.resMode, pick.resValue });
        SetUpscale(Port::kUpscaleSmooth);
        SetMsaa(pick.msaa);
        mState->smooth = pick.smooth;
        mChanged = true;
        SPDLOG_INFO("Graphics for this computer: {}", Port::DescribePick(mGpu, pick));
        fprintf(stderr, "[graphics] for this computer: %s (graphics memory %.1f GB, system %.1f GB)\n",
                Port::DescribePick(mGpu, pick).c_str(), mGpu.memoryBytes / 1073741824.0, mGpu.systemRamBytes / 1073741824.0);
        CVarSave();
    }

    void DrawElement() override {
        State& s = *mState;
        if (mPromptStep != kPromptNone) {
            LanguagePromptPanel();
            return;
        }
        mChanged = ApplyPick();
        ApplyFirstRunGraphics();
        if (Handheld()) {
            DrawHandheld();
            if (mChanged) {
                Store(s);
            }
            return;
        }
        ImDrawList* dl = ImGui::GetWindowDrawList();

        // header: title | subtitle, line
        Text(16, 10, "stadion", gFonts.title);
        Text(190, 11, "|", gFonts.title, Theme::cardBorder);
        Text(206, 14, "PC port · Transfer Pak", gFonts.body, Theme::dim);
        dl->AddRectFilled(P(0, 44), P(DesignW(), 45), Hex(Theme::cardBorder));
        Tools();
        if (getenv("PORT_LAUNCHER_OPEN_GRAPHICS") != nullptr && !mGraphicsTestOpened) { // test hook (as OPEN_TOOLS)
            mGraphicsTestOpened = mGraphics = true;
        }
        if (getenv("PORT_LAUNCHER_OPEN_ENHANCEMENTS") != nullptr && !mGraphicsTestOpened) { // test hook (as OPEN_TOOLS)
            mGraphicsTestOpened = mEnhancements = true;
        }
        if (getenv("PORT_LAUNCHER_OPEN_ENHANCEMENTS2") != nullptr && !mGraphicsTestOpened) { // test hook (as OPEN_TOOLS)
            mGraphicsTestOpened = mEnhancements = mMewtwoRival = true;
        }
        if (getenv("PORT_LAUNCHER_OPEN_STATEXP") != nullptr && !mGraphicsTestOpened) { // test hook (as OPEN_TOOLS)
            mGraphicsTestOpened = mEnhancements = mStatDifficulty = true;
        }
        if (getenv("PORT_LAUNCHER_OPEN_RESTORED") != nullptr && !mGraphicsTestOpened) { // test hook (as OPEN_TOOLS)
            mGraphicsTestOpened = mEnhancements = mRestored = true;
        }
        if (getenv("PORT_LAUNCHER_OPEN_PROMPT") != nullptr && !mPromptTestOpened) { // test hook: the language prompt
            mPromptTestOpened = true;
            if (Port::LanguagePromptDue(s.rom, &mPrompt)) {
                mPromptStep = kPromptAsk;
            }
        }
        if (getenv("PORT_LAUNCHER_OPEN_SOUND") != nullptr && !mSoundTestOpened) { // test hook (as OPEN_TOOLS)
            mSoundTestOpened = mSound = true;
        }
        if (getenv("PORT_LAUNCHER_OPEN_CHEATS") != nullptr && !mCheatsTestOpened) { // test hook (as OPEN_TOOLS)
            mCheatsTestOpened = mCheats = true;
        }

        if (gSaveEditor.IsOpen()) {
            EditorPanel(16, 58, DesignW() - 32, kH - 58 - 16);
            if (mChanged) {
                Store(s);
            }
            return;
        }
        if (mTools) {
            ToolsPanel(16, 58, DesignW() - 32, 366);
        } else if (mControls) {
            ControlsPanel(16, 58, DesignW() - 32, 366);
        } else if (mEnhancements && mStatDifficulty) {
            StatDifficultyPanel(16, 58, DesignW() - 32, 366);
        } else if (mEnhancements && mRestored) {
            RestoredPanel(16, 58, DesignW() - 32, 366);
        } else if (mEnhancements && mMewtwoRival) {
            MewtwoRivalPanel(16, 58, DesignW() - 32, 366);
        } else if (mEnhancements) {
            EnhancementsPanel(16, 58, DesignW() - 32, 366);
        } else if (mGraphics) {
            GraphicsPanel(16, 58, DesignW() - 32, 366);
        } else if (mSound) {
            SoundPanel(16, 58, DesignW() - 32, 366);
        } else if (mCheats) {
            CheatsPanel(16, 58, DesignW() - 32, 366);
        } else {
            for (int i = 0; i < 4; i++) {
                const float cardW = (DesignW() - 32 - 3 * 14) / 4;
                PlayerCard(i, 16 + i * (cardW + 14), 58, cardW, 366);
            }
        }
        ImGui::BeginDisabled(mCapture >= 0);
        BottomBar(0, 440, DesignW(), 116);
        ImGui::EndDisabled();
        if (mChanged) {
            Store(s);
        }
    }

  private:
    // ---- the first-boot language prompt (language_prompt.h) ----
    static constexpr int kPromptNone = 0, kPromptAsk = 1, kPromptAfter = 2;
    int mPromptStep = kPromptNone;
    bool mPromptTestOpened = false;
    Port::LanguagePrompt mPrompt;
    std::string mPromptChoice;

    // PLAY: the language prompt first when it is due, else start
    void RequestPlay(State& s) {
        if (!ReadyToPlay(s)) {
            return;
        }
        if (Port::LanguagePromptDue(s.rom, &mPrompt)) {
            mPromptStep = kPromptAsk;
            mFocusReset = true;
            return;
        }
        *mPlay = true;
    }

    // a paragraph wrapped to `w` design units at (x, y); returns its height in design units
    float Paragraph(float x, float y, float w, const std::string& t, ImFont* font, uint32_t color = Theme::text) {
        ImFont* f = font != nullptr ? font : ImGui::GetFont();
        const float size = (font != nullptr ? font->FontSize * font->Scale : ImGui::GetFontSize()) * mScale;
        ImGui::GetWindowDrawList()->AddText(f, size, P(x, y), Hex(color), t.c_str(), nullptr, w * mScale);
        return f->CalcTextSizeA(size, FLT_MAX, w * mScale, t.c_str()).y / mScale;
    }

    // The prompt, in the system's language and then the ROM's (hippodrome-utils TRANSLATION.md): the question, then
    // "No, continue in <ROM language>" / "Yes, use the AI translation", then where to change it and an OK.
    void LanguagePromptPanel() {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float designH = Handheld() ? kHandheldH : kH;
        const float x = 40, w = DesignW() - 80, top = 24;
        dl->AddRectFilled(P(x - 16, top), P(x + w + 16, designH - 24), Hex(Theme::card), 10 * mScale);
        dl->AddRect(P(x - 16, top), P(x + w + 16, designH - 24), Hex(Theme::cardBorder), 10 * mScale);
        const std::string langs[2] = { mPrompt.locale, mPrompt.rom };
        float y = top + 20;
        if (mPromptStep == kPromptAsk) {
            // (Japanese ROMs can't be loaded yet, so a Japanese system isn't told to dump one)
            const char* body = !mPrompt.official       ? "LANGUAGE_PROMPT_UNOFFICIAL"
                               : mPrompt.locale == "jp" ? "LANGUAGE_PROMPT_OFFICIAL_UNSUPPORTED"
                                                        : "LANGUAGE_PROMPT_OFFICIAL";
            for (int i = 0; i < 2; i++) {
                const std::string& lang = langs[i];
                y += Paragraph(x, y, w, Port::PortText(body, lang, mPrompt.rom, mPrompt.locale), gFonts.body) + 8;
                y += Paragraph(x, y, w, Port::PortText("LANGUAGE_PROMPT_QUESTION", lang), gFonts.body, Theme::green) + 18;
                if (i == 0) {
                    dl->AddRectFilled(P(x, y - 10), P(x + w, y - 9), Hex(Theme::cardBorder));
                }
            }
            const float bw = (w - 20) / 2, bh = 72, by = designH - 24 - 20 - bh;
            const std::string no = Port::PortText("LANGUAGE_PROMPT_NO", langs[0], mPrompt.rom) + "\n" +
                                   Port::PortText("LANGUAGE_PROMPT_NO", langs[1], mPrompt.rom);
            const std::string yes = Port::PortText("LANGUAGE_PROMPT_YES", langs[0], "", mPrompt.locale) + "\n" +
                                    Port::PortText("LANGUAGE_PROMPT_YES", langs[1], "", mPrompt.locale);
            if (Button((no + "##lang-no").c_str(), x, by, bw, bh, gFonts.body)) {
                mPromptChoice.clear();
                mPromptStep = kPromptAfter;
                mFocusReset = true;
            }
            ImGui::PushStyleColor(ImGuiCol_Button, HexV(Theme::green));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertU32ToFloat4(Hex(0x37B24D)));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImGui::ColorConvertU32ToFloat4(Hex(0x268A39)));
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
            mDefaultFocus = (int)mNavItems.size();
            if (Button((yes + "##lang-yes").c_str(), x + bw + 20, by, bw, bh, gFonts.body)) {
                mPromptChoice = mPrompt.locale;
                mPromptStep = kPromptAfter;
                mFocusReset = true;
            }
            ImGui::PopStyleColor(4);
            return;
        }
        for (int i = 0; i < 2; i++) {
            y += Paragraph(x, y, w, Port::PortText("LANGUAGE_PROMPT_AFTER", langs[i]), gFonts.body) + 18;
        }
        const float bw = 260, bh = 56, by = designH - 24 - 20 - bh;
        const std::string ok = Port::PortText("LANGUAGE_PROMPT_OK", langs[0]) == Port::PortText("LANGUAGE_PROMPT_OK", langs[1])
                                   ? Port::PortText("LANGUAGE_PROMPT_OK", langs[0])
                                   : Port::PortText("LANGUAGE_PROMPT_OK", langs[0]) + " / " +
                                         Port::PortText("LANGUAGE_PROMPT_OK", langs[1]);
        mDefaultFocus = (int)mNavItems.size();
        if (Button((ok + "##lang-ok").c_str(), x + (w - bw) / 2, by, bw, bh, gFonts.body) ||
            ImGui::IsKeyPressed(ImGuiKey_Enter)) {
            Port::LanguagePromptAnswered(mPromptChoice);
            mPromptStep = kPromptNone;
            *mPlay = true;
        }
    }

    std::string mToolsStatus;
    bool mToolsTestOpened = false, mTools = false;
    void Tools() {
        const bool testOpen = getenv("PORT_LAUNCHER_OPEN_TOOLS") != nullptr && !mToolsTestOpened;
        ImGui::BeginDisabled(mCapture >= 0 || (gSaveEditor.IsOpen() && !Handheld()));
        const bool opened = Button("Files & help", DesignW() - 160, 8, 144, 30);
        ImGui::EndDisabled();
        if ((opened && mCapture < 0) || testOpen) {
            mToolsTestOpened = true;
            mTools = !mTools;
            mCheckFresh = false; // (the setup check runs again when the page opens)
            mToolsStatus.clear();
            if (Handheld()) GoToPage(mTools ? kPageTools : kPageHome);
        }
    }
    // the save editor in the rectangle (design coordinates), with the launcher's scale, fonts and gamepad focus
    void EditorPanel(float x, float y, float w, float h) {
        Port::SaveEditorStyle style;
        style.scale = mScale;
        style.body = gFonts.body;
        style.small = gFonts.small;
        style.game = gFonts.game;
        style.title = gFonts.title;
        style.handheld = Handheld();
        style.navItem = [this] { return NavItem(); };
        style.setDefaultFocus = [this] { mDefaultFocus = (int)mNavItems.size(); };
        style.resetFocus = [this] { mFocusReset = true; };
        gSaveEditor.Draw(style, P(x, y), P(x + w, y + h));
    }
    // ---- Files & help: the setup check, the Stadium save, troubleshooting and where the files are ----
    Port::LauncherCheck mCheck;
    std::string mCheckRom; // CheckRom's answer when the check ran
    bool mCheckFresh = false;
    void RunCheck() {
        const auto directory = fs::u8path(Ship::Context::GetAppDirectoryPath());
        mCheck = Port::CheckLauncherFiles(directory, mState->save, PreflightSlots(*mState));
        mCheckRom = CheckRom(mState->rom);
        mCheckFresh = true;
    }
    // "3 min ago" for a file's last change, "" if it is not there
    static std::string Age(const fs::path& path) {
        std::error_code ec;
        const auto when = fs::last_write_time(path, ec);
        if (ec) return "";
        const auto secs = std::chrono::duration_cast<std::chrono::seconds>(fs::file_time_type::clock::now() - when).count();
        char buf[48];
        if (secs < 60) return "just now";
        if (secs < 3600) snprintf(buf, sizeof buf, "%lld min ago", (long long)(secs / 60));
        else if (secs < 86400) snprintf(buf, sizeof buf, "%lld h ago", (long long)(secs / 3600));
        else snprintf(buf, sizeof buf, "%lld days ago", (long long)(secs / 86400));
        return buf;
    }
    // a small grey section title with a line under it
    void Section(float x, float y, float w, const char* title) {
        Text(x, y, title, gFonts.small, Theme::dim);
        ImGui::GetWindowDrawList()->AddRectFilled(P(x, y + 18), P(x + w, y + 19), Hex(Theme::cardBorder));
    }
    // a status line: coloured dot and wrapped text; returns its height
    float StatusLine(float x, float y, float w, uint32_t color, const std::string& t) {
        ImGui::GetWindowDrawList()->AddCircleFilled(P(x + 5, y + 8), 4 * mScale, Hex(color));
        return std::max(18.0f, Paragraph(x + 16, y, w - 16, t, gFonts.small, Theme::text)) + 4;
    }

    void ToolsPanel(float x, float y, float w, float h) {
        State& s = *mState;
        const auto directory = fs::u8path(Ship::Context::GetAppDirectoryPath());
        const bool hh = Handheld();
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(P(x, y), P(x + w, y + h), Hex(Theme::card), 8 * mScale);
        dl->AddRect(P(x, y), P(x + w, y + h), Hex(Theme::cardBorder), 8 * mScale);
        Text(x + 14, y + 14, "FILES & HELP", gFonts.body, Theme::text);
        Text(x + 130, y + 15, "Check your setup, manage the Stadium save, get help.", gFonts.small, Theme::dim);
        if (Button("Done", x + w - 108, y + 9, 94, 26)) {
            mTools = false;
            if (hh) GoToPage(kPageHome);
        }
        dl->AddRectFilled(P(x, y + 44), P(x + w, y + 45), Hex(Theme::cardBorder));
        if (!mCheckFresh || mChanged) RunCheck();

        const float colW = (w - 42) / 2, lx = x + 14, rx = x + 28 + colW;
        const float bh = hh ? 34 : 26; // (fingers)

        // left: setup check
        float ly = y + 56;
        Section(lx, ly, colW, "SETUP");
        ly += 26;
        if (mCheckRom.empty()) ly += StatusLine(lx, ly, colW, Theme::green, "Stadium ROM: " + RomLabel() + ", the expected dump.");
        else ly += StatusLine(lx, ly, colW, Theme::red, "Stadium ROM: " + (s.rom.empty() ? std::string("none chosen yet.") : mCheckRom));
        int shown = 0;
        for (const auto& e : mCheck.errors) if (shown++ < 3) ly += StatusLine(lx, ly, colW, Theme::red, e);
        for (const auto& wn : mCheck.warnings) if (shown++ < 3) ly += StatusLine(lx, ly, colW, 0xE0A030, wn);
        if (shown > 3) ly += StatusLine(lx, ly, colW, Theme::dim, std::to_string(shown - 3) + " more: press Check again after fixing these.");
        if (mCheck.errors.empty() && mCheck.warnings.empty()) {
            int paks = 0;
            for (const GbSlot& g : s.gb) paks += g.enabled && !g.rom.empty();
            ly += StatusLine(lx, ly, colW, Theme::green,
                             paks == 0 ? "Save folder ready. No Transfer Pak in use."
                                       : "Save folder and " + std::to_string(paks) + " Game Boy cartridge" + (paks > 1 ? "s" : "") + " ready.");
        }
        if (Button("Check again", lx, ly + 4, 120, bh)) {
            RunCheck();
            mToolsStatus = mCheckRom.empty() && mCheck.errors.empty() && mCheck.warnings.empty() ? "Checked: everything is ready." : "Checked.";
        }
        ly += bh + 18;

        // left: the Stadium save
        Section(lx, ly, colW, "STADIUM SAVE");
        ly += 26;
        {
            const fs::path save = fs::u8path(s.save);
            std::error_code ec;
            const auto size = fs::file_size(save, ec);
            std::string line = FileName(s.save);
            if (!ec) line += "  ·  " + std::to_string(size / 1024) + " KB  ·  changed " + Age(save);
            else line += "  ·  not created yet";
            ly += Paragraph(lx, ly, colW, line, gFonts.body) + 4;
            int backups = 0;
            for (fs::directory_iterator it(fs::u8path(s.save + ".backups"), ec), end; !ec && it != end; it.increment(ec)) backups++;
            ly += 4 + Paragraph(lx, ly, colW, ec && backups == 0 ? "The game creates it the first time it saves."
                                     : backups == 0 ? "A copy of the save is kept each time the game starts (the last five)."
                                                 : std::to_string(backups) + " earlier cop" + (backups == 1 ? "y" : "ies") +
                                                       " kept (one per game start, the last five).",
                      gFonts.small, Theme::dim);
            ly += 6;
        }
        float bx = lx;
        if (Button("Save editor", bx, ly, 110, bh)) {
            OpenSaveEditor(s);
            if (gSaveEditor.IsOpen()) {
                mTools = false;
                if (hh) {
                    GoToPage(kPageSaveEditor);
                    mFocusReset = true; // (this frame still draws the old page: its default would win)
                }
            } else {
                mToolsStatus = gEditorStatus;
            }
        }
        bx += 116;
        if (Button("Export save", bx, ly, 110, bh)) {
            std::string path, error;
            if (Port::ExportStadiumSave(fs::u8path(s.save), directory, path, error)) {
                mToolsStatus = (hh ? "Exported. Choose where to keep the copy." : "Exported to " + path) + " The active save is unchanged.";
                OfferExport(path);
            } else mToolsStatus = error;
        }
        bx += 116;
        if (!hh && Button("Show in folder", bx, ly, 120, bh)) OpenFolder(save_parent(s.save));
        if (hh && Button(Port::AnyCheatSet() ? "Cheats (on)" : "Cheats", bx, ly, 120, bh)) { // (desktop: beside Save editor)
            mTools = false;
            GoToPage(kPageCheats);
            mFocusReset = true;
        }
        ly += bh + 8;

        // right: troubleshooting
        float ry = y + 56;
        Section(rx, ry, colW, "TROUBLESHOOTING");
        ry += 26;
        auto action = [&](const char* label, float bw, const std::string& hint) {
            const bool clicked = Button(label, rx, ry, bw, bh);
            Paragraph(rx + bw + 10, ry + (hint.find('\n') == std::string::npos ? (bh - 14) / 2 : 0), colW - bw - 10, hint,
                      gFonts.small, Theme::dim);
            ry += bh + 8;
            return clicked;
        };
        if (action("Export diagnostics", 170, "A report on this setup for a bug report.\nRead it before you share it.")) {
            std::string path, error;
            if (Port::ExportLauncherDiagnostics(directory, PORT_BUILD_VERSION, RendererName(s.renderer),
                                                RendererName(ActiveRenderer()), path, error)) {
                mToolsStatus = (hh ? std::string("Report written. Choose where to keep it.") : "Report written: " + path);
                OfferExport(path);
            } else mToolsStatus = error;
        }
        if (!hh) {
            if (s.autoPlay && action("Turn off Auto-play", 170, "Auto-play skips this launcher.\nHold Shift while starting to see it.")) {
                s.autoPlay = false;
                mChanged = true;
                mToolsStatus = "Auto-play is off: the launcher shows at every start.";
            }
            if (Renderers().size() > 1 &&
                action("Use the safe renderer", 170, "If the game window stays black or crashes:\nswitches to the most compatible one.")) {
#ifdef __APPLE__
                s.renderer = Fast::FAST3D_SDL_METAL;
#else
                s.renderer = Fast::FAST3D_SDL_OPENGL;
#endif
                s.autoPlay = false; mChanged = true;
                mToolsStatus = std::string("Next start uses ") + RendererName(s.renderer) + ". Auto-play is off.";
            }
        }
        ry += 6;

        // right: where things are
        Section(rx, ry, colW, "WHERE YOUR FILES ARE");
        ry += 26;
        if (hh) {
            ry += Paragraph(rx, ry, colW, "Android/data/com.teamhippodrome.stadion/files on the device: reach it over USB "
                                          "or with a file manager that shows app files.", gFonts.small) + 6;
            ry += Paragraph(rx, ry, colW, "saves/ the Stadium and Game Boy saves   imported/ the files you picked   "
                                          "exports/ and diagnostics/ what Export wrote", gFonts.small, Theme::dim) + 6;
        } else {
            ry += Paragraph(rx, ry, colW, Port::PathUtf8(directory), gFonts.small) + 6;
            ry += Paragraph(rx, ry, colW, "saves/ the Stadium and Game Boy saves   exports/ and diagnostics/ what Export "
                                          "wrote   stadion.cfg.json the settings", gFonts.small, Theme::dim) + 6;
            if (Button("Open folder", rx, ry, 110, bh)) OpenFolder(directory);
            Paragraph(rx + 120, ry + 6, colW - 120, "Start with --launcher to skip Auto-play, --safe-mode to reset the renderer.",
                      gFonts.small, Theme::dim);
        }

        // the last action's result, along the bottom
        if (!mToolsStatus.empty()) {
            const float sy = y + h - 30;
            dl->AddRectFilled(P(x, sy - 6), P(x + w, sy - 5), Hex(Theme::cardBorder));
            std::string status = mToolsStatus;
            std::replace(status.begin(), status.end(), '\n', ' ');
            Paragraph(lx, sy, w - 28, status, gFonts.small, Theme::text);
        }
    }
    static fs::path save_parent(const std::string& save) { return fs::u8path(save).parent_path(); }

    int mRendererFailed = 0; // the requested renderer, when the game started with another (it could not start)
    // design coordinates -> screen
    ImVec2 P(float x, float y) const {
        return ImVec2(std::round((mOrigin.x + x * mScale) * mPixelDensity) / mPixelDensity,
                      std::round((mOrigin.y + y * mScale) * mPixelDensity) / mPixelDensity);
    }

    void Text(float x, float y, const std::string& t, ImFont* font = nullptr, uint32_t color = Theme::text) {
        ImFont* f = font != nullptr ? font : ImGui::GetFont();
        float size = (font != nullptr ? font->FontSize * font->Scale : ImGui::GetFontSize()) * mScale;
        ImGui::GetWindowDrawList()->AddText(f, size, P(x, y), Hex(color), t.c_str());
    }

    // a button at design coordinates; true when clicked
    bool Button(const char* label, float x, float y, float w, float h, ImFont* font = nullptr) {
        ImGui::SetCursorScreenPos(P(x, y));
        if (font != nullptr) ImGui::PushFont(font);
        ImGui::SetWindowFontScale(mScale);
        bool clicked = ImGui::Button(label, ImVec2(w * mScale, h * mScale));
        ImGui::SetWindowFontScale(1.0f);
        if (font != nullptr) ImGui::PopFont();
        return NavItem() || clicked;
    }

    bool Check(const char* label, bool* v, float x, float y) {
        ImGui::SetCursorScreenPos(P(x, y));
        if (gFonts.body != nullptr) ImGui::PushFont(gFonts.body);
        ImGui::SetWindowFontScale(mScale);
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(2 * mScale, 2 * mScale));
        bool changed = ImGui::Checkbox(label, v);
        if (NavItem()) {
            *v = !*v;
            changed = true;
        }
        ImGui::PopStyleVar();
        ImGui::SetWindowFontScale(1.0f);
        if (gFonts.body != nullptr) ImGui::PopFont();
        mChanged |= changed;
        return changed;
    }

    void Image(const char* name, float x, float y, float w, float h, float alpha = 1.0f) {
        ImTextureID tex = Picture(mGui, name);
        if (tex == nullptr) {
            return;
        }
        // keep the picture's aspect ratio inside the box
        ImVec2 size = mGui->GetTextureSize(std::string("launcher_") + name);
        float sc = std::min(w / std::max(1.0f, size.x), h / std::max(1.0f, size.y));
        float iw = size.x * sc, ih = size.y * sc;
        ImGui::GetWindowDrawList()->AddImage(tex, P(x + (w - iw) / 2, y + (h - ih) / 2), P(x + (w + iw) / 2, y + (h + ih) / 2),
                                             ImVec2(0, 0), ImVec2(1, 1), IM_COL32(255, 255, 255, (int)(alpha * 255)));
    }

    // a Game Boy Game Pak drawn in code: the shell in the game's colour, and on the label the title Pokémon that
    // gb_cart_art.cpp rebuilt from the ROM (no picture files: nothing of the games is bundled)
    void Cartridge(const std::string& kind, const Port::GbCartArt* art, float x, float y, float w, float h, float alpha) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const uint32_t shell = kind == "red" ? 0xC4323A : kind == "blue" ? 0x3456C0 : kind == "green" ? 0x3A9446
                               : kind == "yellow" ? 0xEDC232 : 0x7B8089;
        auto shade = [](uint32_t c, float f) {
            auto ch = [&](int s) { return (uint32_t)std::min(255.0f, ((c >> s) & 0xFF) * f) << s; };
            return ch(16) | ch(8) | ch(0);
        };
        const uint32_t dark = shade(shell, 0.72f), light = shade(shell, 1.18f);
        // shell, with the Game Pak's cut top-right corner
        const float cut = 12, r = 6;
        dl->PathLineTo(P(x + r, y));
        dl->PathLineTo(P(x + w - cut, y));
        dl->PathLineTo(P(x + w, y + cut));
        dl->PathArcTo(P(x + w - r, y + h - r), r * mScale, 0.0f, IM_PI * 0.5f);
        dl->PathArcTo(P(x + r, y + h - r), r * mScale, IM_PI * 0.5f, IM_PI);
        dl->PathArcTo(P(x + r, y + r), r * mScale, IM_PI, IM_PI * 1.5f);
        dl->PathFillConvex(Hex(shell, alpha));
        dl->PathLineTo(P(x + r, y));
        dl->PathLineTo(P(x + w - cut, y));
        dl->PathLineTo(P(x + w, y + cut));
        dl->PathArcTo(P(x + w - r, y + h - r), r * mScale, 0.0f, IM_PI * 0.5f);
        dl->PathArcTo(P(x + r, y + h - r), r * mScale, IM_PI * 0.5f, IM_PI);
        dl->PathArcTo(P(x + r, y + r), r * mScale, IM_PI, IM_PI * 1.5f);
        dl->PathStroke(Hex(dark, alpha), ImDrawFlags_Closed, 1.5f * mScale);
        // grip: the recessed bar along the top and ridges down both sides
        dl->AddRectFilled(P(x + 16, y + 7), P(x + w - 22, y + 19), Hex(dark, alpha), 6 * mScale);
        dl->AddRectFilled(P(x + 17, y + 8), P(x + w - 23, y + 12), Hex(light, alpha * 0.35f), 4 * mScale);
        for (int i = 0; i < 5; i++) {
            const float ry = y + 9 + i * 4.0f;
            dl->AddLine(P(x + 4, ry), P(x + 11, ry), Hex(dark, alpha), 1.5f * mScale);
            dl->AddLine(P(x + w - 9, ry + 6), P(x + w - 3, ry + 6), Hex(dark, alpha), 1.5f * mScale);
        }
        // label recess, then the label: SGB colour 0 (white) behind the Pokémon, as on the title screen
        const float lx = x + 10, ly = y + 25, lw = w - 20, lh = h - 46;
        dl->AddRectFilled(P(lx - 2, ly - 2), P(lx + lw + 2, ly + lh + 2), Hex(dark, alpha), 4 * mScale);
        const bool hasArt = art != nullptr && art->width > 0;
        dl->AddRectFilled(P(lx, ly), P(lx + lw, ly + lh), Hex(hasArt ? art->rgb[0] : shade(shell, 0.88f), alpha),
                          3 * mScale);
        if (hasArt) {
            // as large as fits; every edge snapped to the device pixel grid so the pixels stay sharp (whole device
            // pixels per GB pixel when the window is large enough, else a nearest-neighbour look)
            const float dens = mScale * mPixelDensity;
            float n = std::min((lw - 6) / art->width, (lh - 6) / art->height) * dens; // device pixels per GB pixel
            if (n >= 2) n = std::floor(n);
            const float px = n / mPixelDensity; // one GB pixel in ImGui screen units
            const ImVec2 o = P(lx + (lw - art->width * n / dens) / 2, ly + (lh - art->height * n / dens) / 2);
            auto snap = [&](float v) { return std::round(v * mPixelDensity) / mPixelDensity; };
            for (int yy = 0; yy < art->height; yy++) {
                const uint8_t* row = &art->shade[(size_t)yy * art->width];
                for (int xx = 0; xx < art->width;) {
                    const uint8_t c = row[xx];
                    int run = 1;
                    while (xx + run < art->width && row[xx + run] == c) run++;
                    if (c != 0) {
                        dl->AddRectFilled(ImVec2(snap(o.x + xx * px), snap(o.y + yy * px)),
                                          ImVec2(snap(o.x + (xx + run) * px), snap(o.y + (yy + 1) * px)),
                                          Hex(art->rgb[c], alpha));
                    }
                    xx += run;
                }
            }
        }
        // the arrow pressed into the bottom of the shell
        const float ax = x + w / 2, ay = y + h - 17;
        dl->AddTriangleFilled(P(ax - 8, ay), P(ax + 8, ay), P(ax, ay + 8), Hex(dark, alpha));
    }

    void PlayerCard(int i, float x, float y, float w, float h) {
        State& s = *mState;
        GbSlot& g = s.gb[i];
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImGui::PushID(i);
        uint32_t accent = Theme::players[i];
        dl->AddRectFilled(P(x, y), P(x + w, y + h), Hex(Theme::card), 8 * mScale);
        dl->AddRect(P(x, y), P(x + w, y + h), Hex(Theme::cardBorder), 8 * mScale);
        dl->AddRectFilled(P(x, y), P(x + w, y + 3), Hex(accent), 8 * mScale, ImDrawFlags_RoundCornersTop);

        Text(x + 12, y + 14, "PLAYER " + std::to_string(i + 1), gFonts.body, accent);
        bool wasOn = g.enabled;
        Check("On", &g.enabled, x + w - 56, y + 11);
        if (g.enabled && !wasOn && g.rom.empty()) {
            Pick(&g.rom, false, kGbRomFilter, 2); // switching a slot on without a cartridge asks for one
        }

        CartInfo info = InspectCart(g.rom, GbSave(g));
        Cartridge(g.rom.empty() ? "" : info.kind, g.rom.empty() ? nullptr : &CartArt(g.rom), x + (w - 128) / 2, y + 40,
                  128, 134, g.enabled || g.rom.empty() ? 1.0f : 0.45f);

        if (g.rom.empty()) {
            if (Button("Load ROM", x + w / 2 - 45, y + 182, 90, 26)) {
                Pick(&g.rom, false, kGbRomFilter, 2);
                g.enabled = true;
            }
        } else {
            if (Button("Change ROM", x + w / 2 - 70, y + 182, 100, 26)) {
                Pick(&g.rom, false, kGbRomFilter, 2);
            }
            if (Button("x", x + w / 2 + 36, y + 182, 34, 26)) {
                g = GbSlot();
                mChanged = true;
            }
        }

        if (!g.rom.empty()) {
            ImDrawList* d = ImGui::GetWindowDrawList();
            d->AddCircleFilled(P(x + 17, y + 225), 4 * mScale, Hex(g.enabled ? Theme::green : Theme::dim));
            Text(x + 26, y + 214, info.label, gFonts.game);
        } else {
            Text(x + 12, y + 214, "No cartridge", gFonts.game, Theme::dim);
        }
        Text(x + 12, y + 246, "Trainer", gFonts.body, Theme::dim);
        Text(x + 72, y + 246, info.trainer.empty() ? "-" : info.trainer, gFonts.body);
        Text(x + 12, y + 266, "ID", gFonts.body, Theme::dim);
        Text(x + 72, y + 266, info.trainerId.empty() ? "-" : info.trainerId, gFonts.body);

        Text(x + 12, y + 300, "Save", gFonts.body, Theme::dim);
        std::string save = GbSave(g);
        std::string saveName = FileName(save);
        if (saveName.size() > 18) saveName = saveName.substr(0, 15) + "...";
        Text(x + 52, y + 300, saveName, gFonts.small);
        if (Button("Change", x + w - 76, y + 294, 66, 26)) {
            if (g.save.empty()) g.save = save;
            Pick(&g.save, false, kGbSaveFilter, 2, save);
        }

        Text(x + 12, y + h - 26, "Transfer Pak · controller " + std::to_string(i + 1), gFonts.small, Theme::dim);
        if (s.debug && !save.empty() && Button("Edit save", x + w - 90, y + h - 33, 80, 26)) {
            OpenSaveEditor(s, i);
        }
        ImGui::PopID();
    }

    // a button in the given colour
    bool ColorButton(const char* label, float x, float y, float w, float h, uint32_t color, uint32_t hover) {
        ImGui::PushStyleColor(ImGuiCol_Button, HexV(color));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, HexV(hover));
        bool clicked = Button(label, x, y, w, h);
        ImGui::PopStyleColor(2);
        return clicked;
    }

    // Controls: the bindings of one player's N64 inputs (keyboard grey, controller blue); click a binding to change
    // it, right-click to remove it, + adds one. Shown in place of the player cards.
    void ControlsPanel(float x, float y, float w, float h) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(P(x, y), P(x + w, y + h), Hex(Theme::card), 8 * mScale);
        dl->AddRect(P(x, y), P(x + w, y + h), Hex(Theme::cardBorder), 8 * mScale);
        if (mCapture >= 0) {
            UpdateCapture();
        }
        if (mSetup != nullptr) {
            UpdateSetup();
        }
        const auto pads = Port::ConnectedPads();
        const Port::PadInfo* mine = nullptr;
        for (const auto& pd : pads) {
            if (pd.port == mPort) mine = &pd;
        }
        ImGui::BeginDisabled(mCapture >= 0 || mSetup != nullptr);

        Text(x + 14, y + 14, "CONTROLS", gFonts.body, Theme::players[mPort]);
        for (int i = 0; i < 4; i++) {
            ImGui::PushID(i);
            bool on = i == mPort;
            if (ColorButton(("Player " + std::to_string(i + 1)).c_str(), x + 110 + i * 84, y + 9, 78, 26,
                            on ? Theme::cardBorder : Theme::card, Theme::buttonHover)) {
                mPort = i;
            }
            if (on) {
                dl->AddRectFilled(P(x + 110 + i * 84, y + 35), P(x + 188 + i * 84, y + 37), Hex(Theme::players[i]));
            }
            // a dot on the tab when the player has a controller; bright while it is pressed
            if (Port::PadPortBits() & (1 << i)) {
                dl->AddCircleFilled(P(x + 181 + i * 84, y + 15), 3 * mScale,
                                    Hex(Port::PadActive(i) ? 0x7CFC9A : Theme::green, Port::PadActive(i) ? 1.0f : 0.6f));
            }
            ImGui::PopID();
        }
        // the player's controller (pad_assign.h: each connected controller gets a player, in the order they were
        // connected); Change gives the player the next one. A player with a controller is plugged in for the game
        // (Port_ControllerBits); without one, players 2-4 can still be plugged in by hand.
        {
            const float hx = x + 458, hw = (x + w - 252) - hx;
            if (mine != nullptr) {
                dl->AddCircleFilled(P(hx + 5, y + 22), 4 * mScale, Hex(Port::PadActive(mPort) ? 0x7CFC9A : Theme::green));
                std::string name = mine->name;
                if (name.size() > 20) name = name.substr(0, 18) + "...";
                Text(hx + 14, y + 8, name, gFonts.small, Theme::text);
                Text(hx + 14, y + 23, Port::PadActive(mPort) ? "input coming in" : "press a button to test",
                     gFonts.small, Theme::dim);
            } else if (mPort == 0) {
                Text(hx, y + 8, "Keyboard", gFonts.small, Theme::text);
                Text(hx, y + 23, "no controller connected", gFonts.small, Theme::dim);
            } else {
                std::string key = "gPort.Controller" + std::to_string(mPort + 1) + ".PluggedIn";
                bool plugged = CVarGetInteger(key.c_str(), 0) != 0;
                if (Check("Plugged in", &plugged, hx, y + 11)) {
                    CVarSetInteger(key.c_str(), plugged ? 1 : 0);
                    CVarSave();
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("No controller: the game sees controller %d anyway (for 2-4 player battles)", mPort + 1);
                }
            }
            // the next connected controller in connection order (another player's gives up its place)
            if (!pads.empty() && !(pads.size() == 1 && mine != nullptr)) {
                std::vector<Port::PadInfo> byId = pads;
                std::sort(byId.begin(), byId.end(), [](const auto& a, const auto& b) { return a.id < b.id; });
                size_t next = 0;
                if (mine != nullptr) {
                    for (size_t k = 0; k < byId.size(); k++) {
                        if (byId[k].id == mine->id) next = (k + 1) % byId.size();
                    }
                }
                const float bw = mine != nullptr ? 58 : 126;
                if (Button(mine != nullptr ? "Change##pad" : "Use a controller##pad", hx + hw - bw, y + 9, bw, 26, gFonts.small)) {
                    Port::SetPadPort(byId[next].id, mPort);
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Give player %d %s (the player who had it gets this one's place)", mPort + 1,
                                      byId[next].name.c_str());
                }
            }
        }
        if (Button("Reset to defaults", x + w - 246, y + 9, 130, 26)) {
            ResetBindings(mPort);
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(mPort == 0 ? "Keyboard and controller defaults (the same as pokemonStadiumRecomp's)"
                                         : "Controller defaults (the keyboard plays player 1)");
        }
        if (Button("Done", x + w - 108, y + 9, 94, 26)) {
            mControls = false;
        }
        dl->AddRectFilled(P(x, y + 44), P(x + w, y + 45), Hex(Theme::cardBorder));

        constexpr int kRows = 10;
        for (int i = 0; i < kInputCount; i++) {
            float cx = x + 14 + (i / kRows) * 466, cy = y + 56 + (i % kRows) * 29;
            InputRow(i, cx, cy);
        }
        // a connected controller SDL does not know (no mapping): offer to set it up, else the usual hint
        const auto unknown = Port::UnknownJoysticks();
        if (!unknown.empty()) {
            dl->AddCircleFilled(P(x + 19, y + h - 15), 4 * mScale, Hex(0xE0A030));
            Text(x + 30, y + h - 22, "\"" + unknown[0].name + "\" is connected but not recognized: its buttons are unknown.",
                 gFonts.small, Theme::text);
            if (Button("Set it up##padsetup", x + w - 124, y + h - 28, 110, 24, gFonts.small)) {
                StartSetup(unknown[0]);
            }
        } else if (!mSetupResult.empty()) {
            Text(x + 14, y + h - 22, mSetupResult, gFonts.small, Theme::green);
        } else {
            Text(x + 14, y + h - 22,
                 "Click a binding to change it, right-click to remove it, + to add one. Grey: keyboard, blue: controller.",
                 gFonts.small, Theme::dim);
        }
        ImGui::EndDisabled();
        if (mSetup != nullptr) {
            SetupOverlay(x, y, w, h);
        }

        if (mCapture >= 0) {
            dl->AddRectFilled(P(x, y + 45), P(x + w, y + h), Hex(Theme::window, 0.75f), 8 * mScale,
                              ImDrawFlags_RoundCornersBottom);
            float bw = 380, bh = 84, bx = x + (w - bw) / 2, by = y + (h - bh) / 2;
            dl->AddRectFilled(P(bx, by), P(bx + bw, by + bh), Hex(Theme::card), 8 * mScale);
            dl->AddRect(P(bx, by), P(bx + bw, by + bh), Hex(Theme::players[mPort]), 8 * mScale);
            Text(bx + 20, by + 18, std::string("Press a key or controller input for ") + kInputs[mCapture].name,
                 gFonts.body);
            Text(bx + 20, by + 48, "Esc cancels", gFonts.small, Theme::dim);
        }
    }

    void InputRow(int i, float x, float y) {
        const Input& in = kInputs[i];
        ImGui::PushID(i);
        Text(x, y + 5, in.name, gFonts.body, Theme::dim);
        auto list = Bindings(mPort, in);
        constexpr size_t kShown = 3;
        float bx = x + 96;
        for (size_t n = 0; n < list.size() && n < kShown; n++) {
            const Binding& b = list[n];
            std::string label = b.name.size() > 12 ? b.name.substr(0, 9) + "..." : b.name;
            label += "##" + b.id;
            if (ColorButton(label.c_str(), bx, y, 92, 24, b.pad ? 0x23406B : Theme::button,
                            b.pad ? 0x2D528A : Theme::buttonHover)) {
                StartCapture(i, b.id);
            }
            if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
                RemoveBinding(mPort, in, b.id);
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s (%s)", b.name.c_str(), b.pad ? "controller" : "keyboard");
            }
            bx += 98;
        }
        if (list.size() > kShown) {
            Text(bx, y + 6, "+" + std::to_string(list.size() - kShown), gFonts.small, Theme::dim);
        }
        if (Button("+", x + 96 + kShown * 98 + 22, y, 26, 24)) {
            StartCapture(i, "");
        }
        ImGui::PopID();
    }

    // ---- setting up a controller SDL does not know: press each button in turn, giving an SDL mapping ----
    // (saved to gamecontrollerdb.txt, Port::AddPadMapping). Buttons, hats and axes are read from the raw joystick;
    // each step waits until everything is released again.
    struct SetupStep {
        const char* key;   // SDL's mapping name
        const char* prompt;
        bool stick;        // an axis pushed right/down (else a button, maybe an axis or hat standing in for one)
    };
    static constexpr SetupStep kSetupSteps[] = {
        { "a", "Press the bottom face button (N64 A)", false },
        { "b", "Press the right face button (N64 B)", false },
        { "x", "Press the left face button", false },
        { "y", "Press the top face button", false },
        { "start", "Press Start", false },
        { "back", "Press Select / Back / Share", false },
        { "leftshoulder", "Press the left shoulder button (L)", false },
        { "rightshoulder", "Press the right shoulder button (R)", false },
        { "lefttrigger", "Press the left trigger (Z)", false },
        { "righttrigger", "Press the right trigger", false },
        { "dpup", "Press D-pad up", false },
        { "dpdown", "Press D-pad down", false },
        { "dpleft", "Press D-pad left", false },
        { "dpright", "Press D-pad right", false },
        { "leftx", "Push the left stick to the right", true },
        { "lefty", "Push the left stick down", true },
        { "rightx", "Push the right stick to the right (C-buttons)", true },
        { "righty", "Push the right stick down", true },
    };
    SDL_Joystick* mSetup = nullptr;
    Port::UnknownJoystick mSetupPad;
    int mSetupStep = 0;
    bool mSetupArmed = false;
    std::vector<int16_t> mSetupRest; // each axis at rest
    std::string mSetupMap, mSetupResult;

    void StartSetup(const Port::UnknownJoystick& pad) {
        mSetup = SDL_OpenJoystick(pad.id);
        if (mSetup == nullptr) return;
        mSetupPad = pad;
        mSetupStep = 0;
        mSetupArmed = false;
        mSetupMap.clear();
        mSetupResult.clear();
        mSetupRest.assign(SDL_GetNumJoystickAxes(mSetup), 0);
        for (int a = 0; a < (int)mSetupRest.size(); a++) mSetupRest[a] = SDL_GetJoystickAxis(mSetup, a);
    }
    void EndSetup() {
        if (mSetup != nullptr) SDL_CloseJoystick(mSetup);
        mSetup = nullptr;
    }
    // what is held on the joystick, in SDL's mapping words ("b3", "h0.1", "a2", "-a1"...), or "" when nothing is
    std::string SetupInput(bool stick) {
        for (int b = 0; b < SDL_GetNumJoystickButtons(mSetup); b++) {
            if (SDL_GetJoystickButton(mSetup, b)) return "b" + std::to_string(b);
        }
        for (int hh = 0; hh < SDL_GetNumJoystickHats(mSetup); hh++) {
            const Uint8 v = SDL_GetJoystickHat(mSetup, hh);
            if (v == SDL_HAT_UP || v == SDL_HAT_DOWN || v == SDL_HAT_LEFT || v == SDL_HAT_RIGHT) {
                return "h" + std::to_string(hh) + "." + std::to_string(v);
            }
        }
        for (int a = 0; a < (int)mSetupRest.size(); a++) {
            const int rest = mSetupRest[a], v = SDL_GetJoystickAxis(mSetup, a), d = v - rest;
            if (std::abs(d) < 20000) continue;
            const std::string n = std::to_string(a);
            if (stick) return d > 0 ? "a" + n : "a" + n + "~"; // ~: the axis runs the other way
            if (rest < -16000) return "a" + n;                 // a trigger resting at one end
            return (d > 0 ? "+a" : "-a") + n;                  // half an axis as a button
        }
        return "";
    }
    void SetupNext(const std::string& input) {
        if (!input.empty()) mSetupMap += std::string(kSetupSteps[mSetupStep].key) + ":" + input + ",";
        mSetupArmed = false;
        if (++mSetupStep < (int)std::size(kSetupSteps)) return;
        std::string name = mSetupPad.name;
        std::replace(name.begin(), name.end(), ',', ' ');
        const std::string mapping = mSetupPad.guid + "," + name + "," + mSetupMap + "platform:" + SDL_GetPlatform() + ",";
        std::string error;
        mSetupResult = Port::AddPadMapping(mapping, error) ? name + " is set up: it now plays like any other controller."
                                                           : error;
        EndSetup();
    }
    void UpdateSetup() {
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            EndSetup();
            return;
        }
        if (!SDL_JoystickConnected(mSetup)) {
            mSetupResult = "The controller was disconnected.";
            EndSetup();
            return;
        }
        const std::string input = SetupInput(kSetupSteps[mSetupStep].stick);
        if (!mSetupArmed) {
            mSetupArmed = input.empty(); // (the last step's input released)
            return;
        }
        if (!input.empty()) SetupNext(input);
    }
    void SetupOverlay(float x, float y, float w, float h) {
        if (mSetup == nullptr) return;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(P(x, y + 45), P(x + w, y + h), Hex(Theme::window, 0.8f), 8 * mScale, ImDrawFlags_RoundCornersBottom);
        const float bw = 460, bh = 150, bx = x + (w - bw) / 2, by = y + (h - bh) / 2;
        dl->AddRectFilled(P(bx, by), P(bx + bw, by + bh), Hex(Theme::card), 8 * mScale);
        dl->AddRect(P(bx, by), P(bx + bw, by + bh), Hex(Theme::players[mPort]), 8 * mScale);
        Text(bx + 20, by + 14, "Set up " + mSetupPad.name, gFonts.small, Theme::dim);
        Text(bx + 20, by + 40, kSetupSteps[mSetupStep].prompt, gFonts.game);
        char step[48];
        snprintf(step, sizeof step, "Step %d of %d", mSetupStep + 1, (int)std::size(kSetupSteps));
        Text(bx + 20, by + 76, mSetupArmed ? step : "Release all buttons...", gFonts.small, Theme::dim);
        dl->AddRectFilled(P(bx + 20, by + 96), P(bx + bw - 20, by + 99), Hex(Theme::button));
        dl->AddRectFilled(P(bx + 20, by + 96), P(bx + 20 + (bw - 40) * mSetupStep / (float)std::size(kSetupSteps), by + 99),
                          Hex(Theme::players[mPort]));
        if (Button("Skip##setup", bx + bw - 214, by + bh - 40, 90, 28)) SetupNext("");
        if (Button("Cancel##setup", bx + bw - 114, by + bh - 40, 94, 28)) EndSetup();
    }

    void StartCapture(int input, const std::string& replaceId) {
        mCapture = input;
        mCaptureId = replaceId;
        mArmed = false; // the click (or key) that started it must be released first
    }

    void UpdateCapture() {
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            mCapture = -1;
            return;
        }
        if (!mArmed) {
            mArmed = !CaptureBinding(mPort, kInputs[mCapture], mCaptureId, mWindow, false) &&
                     !ImGui::IsAnyMouseDown();
            return;
        }
        if (CaptureBinding(mPort, kInputs[mCapture], mCaptureId, mWindow, true)) {
            mCapture = -1;
        }
    }

    // ---- graphics settings ----
    // (the port's internal resolution, Port::ResolutionSetting in Engine.h (gPort.Resolution.*); libultraship's
    // gMSAAValue and gVsyncEnabled; the config's Window.Fullscreen.Enabled, applied on Play; gPort.Interpolate and
    // gPort.FrameSkip, read by os_devices.cpp). Layout after the usual PC-game and emulator settings pages: one
    // Internal resolution list (Dolphin, DuckStation), Scaling next to it, two presets that light up when they match.
    struct ResEntry {
        int mode, value;
    };
    static constexpr ResEntry kResEntries[] = {
        { Port::kResWindow, 0 }, { Port::kResN64, 1 },     { Port::kResN64, 2 },     { Port::kResN64, 3 },
        { Port::kResN64, 4 },    { Port::kResN64, 5 },     { Port::kResN64, 6 },     { Port::kResHeight, 480 },
        { Port::kResHeight, 720 }, { Port::kResHeight, 1080 }, { Port::kResHeight, 1440 }, { Port::kResHeight, 2160 },
    };
    static constexpr int kMsaa[] = { 1, 2, 4, 8 };

    static int ResIndex(const Port::ResolutionSetting& r) {
        for (int i = 0; i < (int)std::size(kResEntries); i++) {
            const ResEntry& e = kResEntries[i];
            if (e.mode == r.mode && (e.mode == Port::kResWindow || e.value == (e.mode == Port::kResN64 ? r.multiple : r.height))) {
                return i;
            }
        }
        return -1;
    }
    static void SetResolution(const ResEntry& e) {
        Port::ResolutionSetting r = Port::GetResolutionSetting();
        // the N64's own sizes look their best with Integer scaling: picking one from another kind switches Scaling to
        // it (it can be changed back); leaving them goes back to Smooth
        if (e.mode == Port::kResN64 && r.mode != Port::kResN64) r.upscale = Port::kUpscaleExact;
        else if (e.mode != Port::kResN64 && r.mode == Port::kResN64 && r.upscale == Port::kUpscaleExact) {
            r.upscale = Port::kUpscaleSmooth;
        }
        r.mode = e.mode;
        if (e.mode == Port::kResN64) r.multiple = e.value;
        if (e.mode == Port::kResHeight) r.height = e.value;
        Port::SetResolutionSetting(r);
    }
    static void SetUpscale(int upscale) {
        Port::ResolutionSetting r = Port::GetResolutionSetting();
        r.upscale = upscale;
        Port::SetResolutionSetting(r);
    }
    static void SetMsaa(int level) {
        CVarSetInteger("gMSAAValue", level);
        Port::GetWindow()->SetMsaaLevel(level);
    }
    static std::shared_ptr<Ship::Config> WindowConfig() {
        return Port::GetWindow()->GetContext()->GetChildren().GetFirst<Ship::Config>();
    }

    // The Internal resolution list: a combo the width of four buttons, entries named with their pixel size for the
    // current shape. Left/Right on the closed list step to the previous/next entry (keyboard and gamepad, like the
    // button rows); A/Enter opens it on the current entry, B/Escape closes it unchanged.
    void ResolutionCombo(float x, float y, float w) {
        const Port::ResolutionSetting r = Port::GetResolutionSetting();
        const int cur = ResIndex(r);
        ImGui::SetCursorScreenPos(P(x, y));
        ImGui::SetWindowFontScale(mScale);
        const float fh = ImGui::GetFontSize();
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(8 * mScale, std::max(0.0f, (26 * mScale - fh) / 2)));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, ImGui::GetStyle().FrameRounding);
        ImGui::PushStyleColor(ImGuiCol_FrameBg, HexV(Theme::button));
        ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, HexV(Theme::buttonHover));
        ImGui::PushStyleColor(ImGuiCol_Button, HexV(Theme::button));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, HexV(Theme::buttonHover));
        ImGui::PushStyleColor(ImGuiCol_PopupBg, HexV(Theme::card));
        ImGui::PushStyleColor(ImGuiCol_Header, HexV(0x23406B));
        ImGui::PushStyleColor(ImGuiCol_HeaderHovered, HexV(Theme::buttonHover));
        ImGui::SetNextItemWidth(w * mScale);
        const std::string preview = cur >= 0 ? Port::ResolutionLabel(kResEntries[cur].mode, kResEntries[cur].value) : "Custom";
        static int sOpenForTest = getenv("PORT_LAUNCHER_OPEN_RESOLUTION") != nullptr ? 2 : 0; // test hook: the list open
        if (sOpenForTest > 0 && --sOpenForTest == 0) {
            ImGui::OpenPopupEx(ImHashStr("##ComboPopup", 0, ImGui::GetID("##internalres")));
        }
        const bool open = ImGui::BeginCombo("##internalres", preview.c_str(), ImGuiComboFlags_HeightLargest);
        const bool focused = ImGui::IsItemFocused();
        int pick = -1;
        if (open) {
            // (the launcher brings its own window to the front every frame, Draw: the list goes above it)
            ImGui::BringWindowToDisplayFront(ImGui::GetCurrentWindow());
            ImGui::SetWindowFontScale(mScale);
            for (int i = 0; i < (int)std::size(kResEntries); i++) {
                const ResEntry& e = kResEntries[i];
                if (i == 1 || i == 7) ImGui::Separator();
                const std::string label = Port::ResolutionLabel(e.mode, e.value);
                const size_t sp = e.mode == Port::kResWindow ? std::string::npos : label.find(' ');
                const std::string name = label.substr(0, sp), size = sp == std::string::npos ? "" : label.substr(sp + 1);
                ImGui::PushID(i);
                if (ImGui::Selectable(name.c_str(), i == cur)) pick = i;
                if (i == cur && ImGui::IsWindowAppearing()) ImGui::SetItemDefaultFocus();
                if (!size.empty()) {
                    ImGui::SameLine(ImGui::GetContentRegionMax().x - ImGui::CalcTextSize(size.c_str()).x);
                    ImGui::TextColored(HexV(Theme::dim), "%s", size.c_str());
                }
                ImGui::PopID();
            }
            ImGui::EndCombo();
        } else if (focused && cur >= 0) {
            const bool left = ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft) || ImGui::IsKeyPressed(ImGuiKey_LeftArrow);
            const bool right = ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight) || ImGui::IsKeyPressed(ImGuiKey_RightArrow);
            if (left && cur > 0) pick = cur - 1;
            if (right && cur + 1 < (int)std::size(kResEntries)) pick = cur + 1;
        }
        ImGui::PopStyleColor(7);
        ImGui::PopStyleVar(2);
        ImGui::SetWindowFontScale(1.0f);
        if (pick >= 0 && pick != cur) SetResolution(kResEntries[pick]);
    }

    // Internal resolution for the D-pad: < the size >, stepping through the same list as ResolutionCombo
    void ResolutionStepper(float x, float y, float w) {
        const int cur = ResIndex(Port::GetResolutionSetting());
        const int n = (int)std::size(kResEntries);
        if (Button("<##res", x, y, 34, 26) && cur > 0) SetResolution(kResEntries[cur - 1]);
        if (Button(">##res", x + w - 34, y, 34, 26)) SetResolution(kResEntries[cur < 0 ? 0 : std::min(cur + 1, n - 1)]);
        const std::string label = cur >= 0 ? Port::ResolutionLabel(kResEntries[cur].mode, kResEntries[cur].value) : "Custom";
        ImGui::GetWindowDrawList()->AddRectFilled(P(x + 40, y), P(x + w - 40, y + 26), Hex(Theme::button), 5 * mScale);
        const float tw = gFonts.body->CalcTextSizeA(gFonts.body->FontSize * gFonts.body->Scale, FLT_MAX, 0, label.c_str()).x;
        Text(x + (w - tw) / 2, y + 5, label, gFonts.body);
    }

    // the pixel height of the display the window is on (a Retina display's pixels, not its points); 0 if unknown
    static int DisplayPixelHeight() {
        SDL_Window* sdl = MainWindow();
        if (sdl == nullptr) return 0;
        const SDL_DisplayMode* mode = SDL_GetDesktopDisplayMode(SDL_GetDisplayForWindow(sdl));
        if (mode == nullptr || mode->h <= 0) return 0;
        return (int)std::lround(mode->h * std::max(1.0f, mode->pixel_density));
    }

    // a row of buttons, the chosen one highlighted; returns the index clicked, or -1
    int Choice(const char* id, const std::vector<std::string>& labels, int chosen, float x, float y, float bw = 64) {
        int clicked = -1;
        ImGui::PushID(id);
        for (int i = 0; i < (int)labels.size(); i++) {
            ImGui::PushID(i);
            const bool on = i == chosen;
            if (ColorButton(labels[i].c_str(), x + i * (bw + 4), y, bw, 26, on ? 0x23406B : Theme::button,
                            on ? 0x23406B : Theme::buttonHover)) {
                clicked = i;
            }
            ImGui::PopID();
        }
        ImGui::PopID();
        return clicked;
    }

    void GraphicsPanel(float x, float y, float w, float h) {
        State& s = *mState;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(P(x, y), P(x + w, y + h), Hex(Theme::card), 8 * mScale);
        dl->AddRect(P(x, y), P(x + w, y + h), Hex(Theme::cardBorder), 8 * mScale);
        Text(x + 14, y + 14, "GRAPHICS", gFonts.body, Theme::text);
        Text(x + 110, y + 15, "Changes apply at once and are kept for the next start.", gFonts.small, Theme::dim);
        if (Button("Done", x + w - 108, y + 9, 94, 26)) {
            mGraphics = false;
        }
        dl->AddRectFilled(P(x, y + 44), P(x + w, y + 45), Hex(Theme::cardBorder));

        const float lx = x + 14, cx = x + 190, tx = x + 560, pitch = 37;
        float ry = y + 58;
        auto label = [&](const char* name, const std::string& hint) {
            Text(lx, ry + 5, name, gFonts.body);
            Text(tx, ry + 1, hint, gFonts.small, Theme::dim);
        };
        auto onOff = [&](const char* id, bool on) { return Choice(id, { "On", "Off" }, on ? 0 : 1, cx, ry); };

        // Display: windowed or (borderless) fullscreen; the launcher keeps its own window, the game gets this on Play.
        // A handheld is always full screen: there it is the picture's shape instead (the desktop's bottom bar has that).
        if (Handheld()) {
            label("Screen", s.aspect == 1 ? "16:9: 3D scenes show more at the sides." : "4:3: the N64's picture shape.");
            int c = Choice("aspect", { "4:3", "16:9" }, s.aspect, cx, ry);
            if (c >= 0 && c != s.aspect) {
                s.aspect = c;
                mChanged = true;
            }
        } else {
            auto config = WindowConfig();
            const bool full = config != nullptr && config->GetBool("Window.Fullscreen.Enabled", false);
            label("Display", "Fullscreen is borderless;\nF11 switches in-game.");
            int c = Choice("display", { "Windowed", "Fullscreen" }, full ? 1 : 0, cx, ry, 96);
            if (c >= 0 && config != nullptr && (c == 1) != full) {
                config->SetBool("Window.Fullscreen.Enabled", c == 1);
                config->Save();
            }
        }
        ry += pitch;
        const Port::ResolutionSetting r = Port::GetResolutionSetting();
        // Internal resolution: how many pixels the game is drawn with (Port::ResolutionSetting)
        {
            int rw = 0, rh = 0;
            Port::RenderSize(&rw, &rh);
            char hint[128];
            // a fixed size taller than the display is drawn and then shrunk to the display (or the window): it costs
            // the work of the larger picture (2160p is four times the pixels of 1080p; on an M5 MacBook Air's GPU a
            // menu picture took 4.6 ms at 2160p, 1.6 ms at 1080p) for little sharpness
            const int lines = r.mode == Port::kResN64 ? 240 * r.multiple : r.mode == Port::kResHeight ? r.height : 0;
            const int displayLines = DisplayPixelHeight();
            if (lines > 0 && displayLines > 0 && lines > displayLines) {
                snprintf(hint, sizeof hint, "Taller than this display (%d lines):\nslower, hardly sharper. Try %dp.",
                         displayLines, displayLines >= 1440 ? 1440 : displayLines >= 1080 ? 1080 : 720);
            } else if (rw > 0) {
                snprintf(hint, sizeof hint, "Draws %d x %d.\nLower it if the game is slow.", rw, rh);
            } else {
                snprintf(hint, sizeof hint, "Lower it if the game is slow.");
            }
            label("Internal resolution", hint);
            if (Handheld()) ResolutionStepper(cx, ry, 4 * 64 + 3 * 4);
            else ResolutionCombo(cx, ry, 4 * 64 + 3 * 4);
        }
        ry += pitch;
        // Scaling: how a fixed resolution's picture is stretched to the window (not used by Match window)
        {
            const bool used = r.mode != Port::kResWindow;
            label("Scaling", used ? "How the picture is stretched to the window.\nInteger: largest whole multiple, black borders."
                                  : "Not used: the picture already\nmatches the window.");
            ImGui::BeginDisabled(!used);
            int c = Choice("scaling", { "Integer", "Sharp", "Smooth" }, used ? r.upscale : Port::kUpscaleSmooth, cx, ry, 84);
            ImGui::EndDisabled();
            if (c >= 0 && used) SetUpscale(c);
        }
        ry += pitch;
        // anti-aliasing (MSAA)
        const int msaa = CVarGetInteger("gMSAAValue", 1);
        {
            int chosen = 0;
            for (int i = 0; i < (int)std::size(kMsaa); i++) {
                if (msaa == kMsaa[i]) chosen = i;
            }
            label("Anti-aliasing", "Smooths jagged edges.\nCosts speed on weak chips.");
            int c = Choice("msaa", { "Off", "2x", "4x", "8x" }, chosen, cx, ry);
            if (c >= 0) SetMsaa(kMsaa[c]);
        }
        ry += pitch;
        const bool vsync = CVarGetInteger("gVsyncEnabled", 1) != 0;
        {
            label("VSync", "Stops tearing.");
            int c = onOff("vsync", vsync);
            if (c >= 0) CVarSetInteger("gVsyncEnabled", c == 0 ? 1 : 0);
        }
        ry += pitch;
        // Smooth motion (frame interpolation)
        {
            label("Smooth motion", "In-between frames for the 3D scenes the game\ndraws at 30 or 20 per second.");
            int c = onOff("smooth", s.smooth);
            if (c >= 0) {
                s.smooth = c == 0;
                mChanged = true;
            }
        }
        ry += pitch;
        // frame skipping when drawing falls behind (os_devices.cpp, WantSkipWhileBehind)
        const bool skip = CVarGetInteger("gPort.FrameSkip", 1) != 0;
        {
            label("Keep full speed", "Skips frames rather than\nslowing the game down.");
            int c = onOff("skip", skip);
            if (c >= 0) CVarSetInteger("gPort.FrameSkip", c == 0 ? 1 : 0);
        }

        // presets: lit when the settings match one (Display is not part of them). Recommended is picked for this
        // machine's graphics chip and the game window's size (graphics_advisor.h).
        const Port::GraphicsPick& pick = Recommended();
        const bool pickedRes = r.mode == pick.resMode && (pick.resMode == Port::kResWindow ||
                                                          (pick.resMode == Port::kResN64 && r.multiple == pick.resValue) ||
                                                          (pick.resMode == Port::kResHeight && r.height == pick.resValue));
        const bool recommended = pickedRes && msaa == pick.msaa && vsync && s.smooth == pick.smooth && skip;
        const bool lowPower = r.mode == Port::kResN64 && r.multiple == 2 && r.upscale == Port::kUpscaleSmooth &&
                              msaa == 1 && vsync && !s.smooth && skip;
        auto apply = [&](const ResEntry& e, int msaaLevel, bool smooth) {
            SetResolution(e);
            SetUpscale(Port::kUpscaleSmooth);
            SetMsaa(msaaLevel);
            CVarSetInteger("gVsyncEnabled", 1);
            CVarSetInteger("gPort.FrameSkip", 1);
            s.smooth = smooth;
            mChanged = true;
        };
        const float by = y + h - 40;
        dl->AddRectFilled(P(x, by - 8), P(x + w, by - 7), Hex(Theme::cardBorder));
        Text(lx, by + 6, "Preset:", gFonts.body);
        const uint32_t lit = 0x23406B;
        if (ColorButton("Recommended", lx + 66, by, 120, 28, recommended ? lit : Theme::button,
                        recommended ? lit : Theme::buttonHover)) {
            apply({ pick.resMode, pick.resValue }, pick.msaa, pick.smooth);
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Picked for this computer: %s.\nVSync and Keep full speed on.",
                              Port::DescribePick(mGpu, pick).c_str());
        }
        if (ColorButton("Low-power", lx + 192, by, 110, 28, lowPower ? lit : Theme::button,
                        lowPower ? lit : Theme::buttonHover)) {
            apply({ Port::kResN64, 2 }, 1, false);
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("For integrated graphics such as Intel HD 520: 2x (640 x 480), Smooth scaling,\n"
                              "anti-aliasing and Smooth motion off, VSync and Keep full speed on.");
        }
        Text(x + w - 160, by + 7, std::string("Current: ") + (recommended ? "Recommended" : lowPower ? "Low-power" : "Custom"),
             gFonts.small, Theme::dim);
        CVarSave();
    }

    // launcher > Graphics > Enhancements: the hippodrome-utils options (enhancements/enhancements.h), all off (or
    // Vanilla) by default so the game plays and looks as on the N64
    void EnhancementsPanel(float x, float y, float w, float h) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(P(x, y), P(x + w, y + h), Hex(Theme::card), 8 * mScale);
        dl->AddRect(P(x, y), P(x + w, y + h), Hex(Theme::cardBorder), 8 * mScale);
        Text(x + 14, y + 14, "ENHANCEMENTS", gFonts.body, Theme::text);
        Text(x + 140, y + 15, "Additions to the original game. On by default; turn off any you do not want.", gFonts.small, Theme::dim);
        if (Button("Done", x + w - 108, y + 9, 94, 26)) {
            mEnhancements = mStatDifficulty = mRestored = mMewtwoRival = false;
        }
        if (Button("Restored content", x + w - 262, y + 9, 146, 26)) {
            mRestored = true;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Gallery, Nidoqueen's animation and Jynx's colour from other Stadium releases you provide");
        }
        if (Button("Mewtwo and rival", x + w - 416, y + 9, 146, 26)) {
            mMewtwoRival = true;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Harder vs Mewtwo and the Gym Leader Castle rival fix");
        }
        dl->AddRectFilled(P(x, y + 44), P(x + w, y + 45), Hex(Theme::cardBorder));
        const float lx = x + 14, cx = x + 190, tx = x + 370;
        float ry = y + 60;
        auto row = [&](const char* name, const char* id, const char* hint, bool on) {
            Text(lx, ry + 5, name, gFonts.body);
            Text(tx, ry + 1, hint, gFonts.small, Theme::dim);
            const int c = Choice(id, { "On", "Off" }, on ? 0 : 1, cx, ry);
            ry += 46;
            return c;
        };
        int c = row("Move descriptions", "movedesc",
                    "In battle, hold a Control Pad direction in the move menu to read the move on the\n"
                    "C button of that direction: type, power, accuracy and what it does.",
                    Port_Enh_MoveDescriptionsEnabled() != 0);
        if (c >= 0) {
            Port_Enh_SetMoveDescriptionsEnabled(c == 0);
        }
        c = row("Order queueing", "queue",
                "Against the COM, press Z while the turn plays out to pick your next order (A / B, then its\n"
                "button). It is entered as soon as your menu comes up; Z takes it back, L goes back a step.",
                Port_Enh_OrderQueueEnabled() != 0);
        if (c >= 0) {
            Port_Enh_SetOrderQueueEnabled(c == 0);
        }
        c = row("Summary bars", "bars",
                "During a battle, a card for each Pokémon of both sides beside the picture (in the room a\n"
                "wider window leaves): HP, status, the moves seen so far and the opponent's Speed estimate.",
                Port_Enh_SummaryBarsEnabled() != 0);
        if (c >= 0) {
            Port_Enh_SetSummaryBarsEnabled(c == 0);
        }
        c = row("Trainer memory", "memory",
                "Before you pick your Pokémon for a cup or the castle, press a C button to see what you have\n"
                "learned about its trainers: their teams, the moves seen and Speed estimates. Kept beside the save.",
                Port_Enh_TrainerMemoryEnabled() != 0);
        if (c >= 0) {
            Port_Enh_SetTrainerMemoryEnabled(c == 0);
        }
        {
            // three wider choices: the hint goes under them
            static const int kModes[3] = { PORT_HUE_RESTRICTED, PORT_HUE_UNRESTRICTED, PORT_HUE_OFF };
            const int mode = Port_Enh_HueChoiceMode();
            int chosen = 2;
            for (int i = 0; i < 3; i++) {
                if (kModes[i] == mode) chosen = i;
            }
            Text(lx, ry + 5, "Hue choice", gFonts.body);
            c = Choice("hue", { "Restricted", "Unrestricted", "Off" }, chosen, cx, ry, 96);
            Text(lx, ry + 33,
                 "Pick each Pokémon's colour on its card in the team select screens: L / R (15° steps) or the stick (smooth),\n"
                 "Z for the game's own. Restricted: only the hues a nickname can give that species. Kept in a file beside the save.",
                 gFonts.small, Theme::dim);
            ry += 70;
            if (c >= 0) Port_Enh_SetHueChoiceMode(kModes[c]);
        }
        {
            hu_se_bounds r[2];
            Port_Enh_StatExpBounds(PORT_SE_RENTAL, &r[0]);
            Port_Enh_StatExpBounds(PORT_SE_OPPONENT, &r[1]);
            const bool vanilla = !hu_se_bounds_active(&r[0]) && !hu_se_bounds_active(&r[1]);
            Text(lx, ry + 5, "Stat Exp difficulty", gFonts.body);
            if (ColorButton(vanilla ? "Vanilla" : "Changed", cx, ry, 132, 26, vanilla ? Theme::button : 0x23406B,
                            vanilla ? Theme::buttonHover : 0x23406B)) {
                mStatDifficulty = true;
            }
            auto name = [](const hu_se_bounds& b) {
                return b.min.mode == b.max.mode ? std::string(hu_se_mode_name(b.min.mode))
                                                : std::string(hu_se_mode_name(b.min.mode)) + " to " + hu_se_mode_name(b.max.mode);
            };
            Text(tx, ry + 1,
                 std::string("The lowest and highest Stat Exp of the rental Pokémon and of the opponents, each a\n"
                             "preset (Casual to Kaizo) or your own value. Now: rentals ") +
                     name(r[0]) + ", opponents " + name(r[1]) + ".",
                 gFonts.small, Theme::dim);
            ry += 60;
        }
    }

    // launcher > Graphics > Enhancements > Mewtwo and rival: the enhancements of this game's own battles
    // (hippodrome-utils docs/specs/game_specific/1): Harder vs Mewtwo (HARDER_VS_MEWTWO.md; its labels are the spec's)
    // and the rival fix (RIVAL_BUG_FIX.md)
    void MewtwoRivalPanel(float x, float y, float w, float h) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(P(x, y), P(x + w, y + h), Hex(Theme::card), 8 * mScale);
        dl->AddRect(P(x, y), P(x + w, y + h), Hex(Theme::cardBorder), 8 * mScale);
        Text(x + 14, y + 14, "MEWTWO AND RIVAL", gFonts.body, Theme::text);
        Text(x + 180, y + 15, "Enhancements of the Vs. Mewtwo battle and the Gym Leader Castle's rival.", gFonts.small,
             Theme::dim);
        if (Button("Back", x + w - 108, y + 9, 94, 26)) {
            mMewtwoRival = false;
        }
        dl->AddRectFilled(P(x, y + 44), P(x + w, y + 45), Hex(Theme::cardBorder));
        const float lx = x + 14, cx = x + 190, tx = x + 370;
        float ry = y + 60;
        {
            static const char* kHints[PORT_MEWTWO_TIERS] = {
                "Off: the original battle.",
                "Easy: 10%",
                "Medium: 30%",
                "Hard: 50%",
                "Lunatic: 80%",
                "Kaizo: No blunders and no move skips.",
            };
            const int tier = Port_Enh_HarderMewtwo();
            Text(lx, ry + 5, "Harder vs Mewtwo", gFonts.body);
            const int c = Choice("mewtwo", { "Off", "Easy", "Medium", "Hard", "Lunatic", "Kaizo" }, tier, cx, ry, 80);
            if (c >= 0) Port_Enh_SetHarderMewtwo(c);
            Text(lx, ry + 33,
                 std::string("Mewtwo knows twelve moves (Heal Bell and Earthquake among them), cannot be frozen and, in Round 2, "
                             "acts twice a turn.\nIts play gets sharper with each setting. Now: ") +
                     kHints[tier >= 0 && tier < PORT_MEWTWO_TIERS ? tier : 0],
                 gFonts.small, Theme::dim);
            ry += 70;
        }
        {
            Text(lx, ry + 5, "Rival fix", gFonts.body);
            Text(tx, ry + 1,
                 "In the Gym Leader Castle, the rival's team follows your Game Boy\n"
                 "game's starter even with a registered team (the game took those as\n"
                 "rentals). The starter is noted when a team is registered.",
                 gFonts.small, Theme::dim);
            const int c = Choice("rival", { "On", "Off" }, Port_Enh_RivalFixEnabled() != 0 ? 0 : 1, cx, ry);
            if (c >= 0) Port_Enh_SetRivalFixEnabled(c == 0);
            ry += 58;
        }
    }

    // launcher > Graphics > Enhancements > Restored content (RESTORED_CONTENT.md, restored_content.cpp): up to three
    // other Stadium releases beside the ROM, and the choices they make possible (each shown only when both versions
    // of it are there)
    void RestoredPanel(float x, float y, float w, float h) {
        State& s = *mState;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(P(x, y), P(x + w, y + h), Hex(Theme::card), 8 * mScale);
        dl->AddRect(P(x, y), P(x + w, y + h), Hex(Theme::cardBorder), 8 * mScale);
        Text(x + 14, y + 14, "RESTORED CONTENT", gFonts.body, Theme::text);
        Text(x + 180, y + 15, "Content another Stadium release has: provide that ROM beside yours.", gFonts.small,
             Theme::dim);
        if (Button("Back", x + w - 108, y + 9, 94, 26)) {
            mRestored = false;
        }
        dl->AddRectFilled(P(x, y + 44), P(x + w, y + 45), Hex(Theme::cardBorder));
        const float lx = x + 14, cx = x + 190, tx = x + 420;
        float ry = y + 58;
        CheckRom(s.rom);
        const PortRomVersion loaded = sCheckedRomVersion;
        std::vector<PortRomVersion> extras;
        for (int i = 0; i < 3; i++) {
            std::string& path = s.extraRoms[i];
            PortRomVersion v = PORT_ROM_VERSION_COUNT;
            std::string status;
            if (!path.empty()) {
                v = ExtraRomVersionOf(path);
                status = v == PORT_ROM_VERSION_COUNT ? "not an accepted Stadium dump"
                                                     : std::string("Pokémon Stadium (") + Port::RomVersionName(v) + ")";
            }
            extras.push_back(v);
            ImGui::PushID(i);
            Text(lx, ry + 5, i == 0 ? "Other releases" : "", gFonts.body);
            Text(cx, ry + 5, path.empty() ? std::string("none") : FileName(path), gFonts.body,
                 path.empty() ? Theme::dim : Theme::text);
            if (!status.empty()) {
                Text(tx, ry + 6, status, gFonts.small, v == PORT_ROM_VERSION_COUNT ? Theme::red : Theme::green);
            }
            if (Button(path.empty() ? "Add" : "Change", x + w - 190, ry, 84, 26)) {
                Pick(&path, false, kRomFilter, 2, s.rom);
            }
            if (!path.empty() && Button("Remove", x + w - 100, ry, 84, 26)) {
                path.clear();
                mChanged = true;
            }
            ImGui::PopID();
            ry += 34;
        }
        Text(lx, ry + 2,
             "Gallery: needs an English ROM (USA or Europe) beside a French, German, Spanish or Italian one. "
             "Nidoqueen and the Nintendo Cups: the Japanese ROM.\nJynx: USA 1.0 or the Japanese ROM for the Original colour, any later "
             "release for Purple. The choices below appear once both versions are there.",
             gFonts.small, Theme::dim);
        ry += 44;
        dl->AddRectFilled(P(x, ry), P(x + w, ry + 1), Hex(Theme::cardBorder));
        ry += 12;
        const Port::RestoredContentChoices c = Port::RestoredChoicesFor(loaded, extras);
        Text(lx, ry + 5, "Gallery", gFonts.body);
        Text(cx, ry + 5, c.gallery ? "available" : "needs an English ROM", gFonts.body,
             c.gallery ? Theme::green : Theme::dim);
        ry += 34;
        Text(lx, ry + 5, "Nintendo Cups", gFonts.body);
        Text(cx, ry + 5, c.nintendoCup ? "available" : "needs the Japanese ROM", gFonts.body,
             c.nintendoCup ? Theme::green : Theme::dim);
        Text(tx, ry + 6, "Cups '97, '98 and '99 on the stadium select screen, beside the Poké Cup.", gFonts.small,
             Theme::dim);
        ry += 34;
        if (c.jynx) {
            const int color = Port_Enh_JynxColor();
            const bool original = color == PORT_JYNX_ROM ? c.jynxOriginalDefault : color == PORT_JYNX_ORIGINAL;
            Text(lx, ry + 5, "Jynx's colour", gFonts.body);
            const int ch = Choice("jynx", { "Original", "Purple" }, original ? 0 : 1, cx, ry, 84);
            Text(tx, ry + 1, "Original: as in USA 1.0 and Japan. Purple: as in the later releases.", gFonts.small,
                 Theme::dim);
            if (ch >= 0) Port_Enh_SetJynxColor(ch == 0 ? PORT_JYNX_ORIGINAL : PORT_JYNX_PURPLE);
            ry += 46;
        }
        if (c.nidoqueen) {
            const int anim = Port_Enh_NidoqueenAnimation();
            Text(lx, ry + 5, "Nidoqueen", gFonts.body);
            const int ch = Choice("nidoqueen", { "International", "Japanese" },
                                  anim == PORT_NIDOQUEEN_JAPANESE ? 1 : 0, cx, ry, 110);
            Text(tx, ry + 1, "Nidoqueen's animation: the one of the western releases, or the Japanese one.",
                 gFonts.small, Theme::dim);
            if (ch >= 0) Port_Enh_SetNidoqueenAnimation(ch == 0 ? PORT_NIDOQUEEN_INTERNATIONAL : PORT_NIDOQUEEN_JAPANESE);
            ry += 46;
        }
    }

    // launcher > Graphics > Enhancements > Stat Exp (STATEXP_DIFFICULTY): a column per group with Vanilla, the five
    // presets and Custom; the range in use, and once custom its two sliders and any error (a range with its maximum
    // below its minimum stays vanilla until it is fixed).
    void StatDifficultyPanel(float x, float y, float w, float h) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(P(x, y), P(x + w, y + h), Hex(Theme::card), 8 * mScale);
        dl->AddRect(P(x, y), P(x + w, y + h), Hex(Theme::cardBorder), 8 * mScale);
        Text(x + 14, y + 14, "STAT EXP DIFFICULTY", gFonts.body, Theme::text);
        Text(x + 190, y + 15, "Vanilla keeps the game's own values. Harder: more Stat Exp for opponents, less for rentals.",
             gFonts.small, Theme::dim);
        if (Button("Back", x + w - 108, y + 9, 94, 26)) {
            mStatDifficulty = false;
        }
        dl->AddRectFilled(P(x, y + 44), P(x + w, y + 45), Hex(Theme::cardBorder));
        static const char* const kNames[2] = { "Rental Pokémon", "Opponent Pokémon" };
        static const char* const kHints[2] = {
            "The rentals on the Pokémon select screen and Battle Now's teams,\nas their cards show them. Not in Free Battle.",
            "The cup, Gym Leader Castle and Mewtwo trainers and Battle Now's\nCOM. Not in Free Battle." };
        const float colW = (w - 42) / 2;
        for (int g = 0; g < 2; g++) {
            const float cx = x + 14 + g * (colW + 14);
            const hu_se_side side = g == PORT_SE_RENTAL ? HU_SE_RENTAL : HU_SE_OPPONENT;
            float ry = y + 58;
            hu_se_bounds r;
            Port_Enh_StatExpBounds(g, &r);
            Text(cx, ry + 5, kNames[g], gFonts.body);
            Text(cx, ry + 26, kHints[g], gFonts.small, Theme::dim);
            ry += 62;
            ImGui::PushID(g);
            bool changed = false;
            // a bound: its seven modes in two rows (Vanilla Casual Easy Medium / Hard Kaizo Custom), the value of a
            // preset beside them, and a slider once it is Custom; a Minimum above the Maximum moves the other one
            auto bound = [&](const char* label, const char* id, hu_se_bound& b, bool is_min) {
                const float bx = cx + 84;
                Text(cx, ry + 5, label, gFonts.body);
                ImGui::PushID(id);
                const int c1 = Choice("m1", { "Vanilla", "Casual", "Easy", "Medium" },
                                      b.mode <= HU_SE_MEDIUM ? b.mode : -1, bx, ry, 70);
                const int c2 = Choice("m2", { "Hard", "Kaizo", "Custom" },
                                      b.mode >= HU_SE_HARD ? b.mode - HU_SE_HARD : -1, bx, ry + 30, 70);
                bool bound_changed = false;
                if (c1 >= 0 || c2 >= 0) {
                    const uint8_t mode = (uint8_t)(c1 >= 0 ? c1 : HU_SE_HARD + c2);
                    if (mode == HU_SE_CUSTOM && b.mode != HU_SE_CUSTOM) {
                        uint16_t v; // Custom starts from the value the bound had
                        b.custom = hu_se_bound_value(&b, side, &v) ? v : (is_min ? 0 : 65535);
                    }
                    b.mode = mode;
                    bound_changed = true;
                }
                uint16_t v;
                if (b.mode != HU_SE_CUSTOM && hu_se_bound_value(&b, side, &v)) {
                    Text(bx + 4 * 74 + 6, ry + 5, std::to_string(v), gFonts.body, Theme::dim);
                }
                ry += 62;
                if (b.mode == HU_SE_CUSTOM) {
                    ImGui::SetCursorScreenPos(P(bx, ry));
                    ImGui::SetNextItemWidth((colW - 84) * mScale);
                    ImGui::PushStyleColor(ImGuiCol_SliderGrab, HexV(0x4C7BD9));
                    ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, HexV(0x6E95E6));
                    int value = b.custom;
                    if (ImGui::SliderInt("##value", &value, 0, 65535, "%d", ImGuiSliderFlags_AlwaysClamp)) {
                        b.custom = (uint16_t)value;
                        bound_changed = true;
                    }
                    ImGui::PopStyleColor(2);
                    ry += 34;
                }
                ImGui::PopID();
                if (bound_changed) {
                    hu_se_bounds_fix(&r, side, is_min);
                    changed = true;
                }
            };
            bound("Minimum", "min", r.min, true);
            bound("Maximum", "max", r.max, false);
            uint16_t lo, hi;
            const bool has_lo = hu_se_bound_value(&r.min, side, &lo), has_hi = hu_se_bound_value(&r.max, side, &hi);
            std::string summary = "The game's own Stat Exp.";
            if (has_lo && has_hi) {
                summary = "Stat Exp from " + std::to_string(lo) + " to " + std::to_string(hi) + " (out of 65535).";
            } else if (has_lo) {
                summary = "Stat Exp at least " + std::to_string(lo) + " (out of 65535).";
            } else if (has_hi) {
                summary = "Stat Exp at most " + std::to_string(hi) + " (out of 65535).";
            }
            if (has_lo || has_hi) {
                summary += "\nThe stats are worked out again; DVs are not changed.";
            }
            Text(cx, ry + 2, summary, gFonts.small, Theme::dim);
            ImGui::PopID();
            if (changed) {
                Port_Enh_SetStatExpBounds(g, &r);
            }
        }
    }

    // launcher > Sound: CVars gSound.*, handed to the audio paths at once (Port::ApplySoundSettings, sound_settings.h)
    void SoundPanel(float x, float y, float w, float h) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(P(x, y), P(x + w, y + h), Hex(Theme::card), 8 * mScale);
        dl->AddRect(P(x, y), P(x + w, y + h), Hex(Theme::cardBorder), 8 * mScale);
        Text(x + 14, y + 14, "SOUND", gFonts.body, Theme::text);
        Text(x + 90, y + 15, "Changes apply at once and are kept for the next start.", gFonts.small, Theme::dim);
        if (Button("Done", x + w - 108, y + 9, 94, 26)) {
            mSound = false;
        }
        dl->AddRectFilled(P(x, y + 44), P(x + w, y + 45), Hex(Theme::cardBorder));
        bool changed = false;

        // volumes (left column)
        const float lx = x + 14, sx = x + 150, sw = 250;
        float ry = y + 60;
        auto volume = [&](const char* name, const char* cvar, const char* hint) {
            Text(lx, ry + 4, name, gFonts.body);
            int v = std::clamp(CVarGetInteger(cvar, 100), 0, 100);
            ImGui::SetCursorScreenPos(P(sx, ry));
            ImGui::SetNextItemWidth(sw * mScale);
            ImGui::PushStyleColor(ImGuiCol_SliderGrab, HexV(0x4C7BD9));
            ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, HexV(0x6E95E6));
            const std::string id = std::string("##") + cvar;
            if (Handheld()) { // the D-pad cannot drag a slider: - and + in steps of 10
                ImGui::PopStyleColor(2);
                const auto set = [&](int nv) { nv = std::clamp(nv, 0, 100); if (nv != v) { CVarSetInteger(cvar, nv); changed = true; } };
                if (Button(("-" + id).c_str(), sx, ry, 34, 26)) set(v - 10);
                if (Button(("+" + id).c_str(), sx + sw - 34, ry, 34, 26)) set(v + 10);
                ImDrawList* d = ImGui::GetWindowDrawList();
                d->AddRectFilled(P(sx + 40, ry), P(sx + sw - 40, ry + 26), Hex(Theme::button), 5 * mScale);
                d->AddRectFilled(P(sx + 40, ry), P(sx + 40 + (sw - 80) * v / 100.0f, ry + 26), Hex(0x2C4C80), 5 * mScale);
                char pct[16];
                snprintf(pct, sizeof pct, v == 0 ? "off" : "%d%%", v);
                Text(sx + sw / 2 - 14, ry + 5, pct, gFonts.body);
                ry += 44;
                return;
            }
            if (ImGui::SliderInt(id.c_str(), &v, 0, 100, v == 0 ? "off" : "%d%%", ImGuiSliderFlags_AlwaysClamp)) {
                CVarSetInteger(cvar, v);
                changed = true;
            }
            ImGui::PopStyleColor(2);
            if (ImGui::IsItemHovered() && hint != nullptr) ImGui::SetTooltip("%s", hint);
            ry += 44;
        };
        volume("Master", "gSound.Master", "All sound, the Game Boy included");
        volume("Music", "gSound.Music", "The game's songs");
        volume("Sound effects", "gSound.Effects", "Menus, moves and the other effects");
        volume("Voices", "gSound.Voices", "Pokémon cries and the announcer");
        volume("Game Boy", "gSound.GameBoy", "The Game Boy games in the GB Tower");

        // switches (right column)
        const float cx = x + 470, ox = x + 640;
        float oy = y + 60;
        auto option = [&](const char* name, const char* hint, const char* id, const std::vector<std::string>& labels,
                          int chosen, float bw) {
            Text(cx, oy + 5, name, gFonts.body);
            const int c = Choice(id, labels, chosen, ox, oy, bw);
            Text(cx, oy + 30, hint, gFonts.small, Theme::dim);
            oy += 74;
            return c;
        };
        {
            const int c = option("Sound", "Off silences everything (the game runs as before).", "snd-on", { "On", "Off" },
                                 CVarGetInteger("gSound.On", 1) != 0 ? 0 : 1, 64);
            if (c >= 0) {
                CVarSetInteger("gSound.On", c == 0 ? 1 : 0);
                changed = true;
            }
        }
        {
            const int c = option("In the background", "Silent while another window is in front.", "snd-bg",
                                 { "Play", "Mute" }, CVarGetInteger("gSound.MuteInBackground", 0) != 0 ? 1 : 0, 64);
            if (c >= 0) {
                CVarSetInteger("gSound.MuteInBackground", c);
                changed = true;
            }
        }
        {
            const int c = option("Sound delay", "Long helps when the sound crackles on a slow PC.\nApplies when the game starts.",
                                 "snd-delay", { "Short", "Normal", "Long" }, std::array<int, 3>{ 1, 0, 2 }[std::clamp(
                                                                               CVarGetInteger("gSound.Delay", 0), 0, 2)],
                                 72);
            if (c >= 0) {
                CVarSetInteger("gSound.Delay", std::array<int, 3>{ 1, 0, 2 }[c]); // buttons: short, normal, long
                changed = true;
            }
        }

        // defaults
        const float by = y + h - 40;
        dl->AddRectFilled(P(x, by - 8), P(x + w, by - 7), Hex(Theme::cardBorder));
        if (Button("Defaults", lx, by, 90, 28)) {
            for (const char* cvar : { "gSound.Master", "gSound.Music", "gSound.Effects", "gSound.Voices", "gSound.GameBoy" }) {
                CVarSetInteger(cvar, 100);
            }
            CVarSetInteger("gSound.On", 1);
            CVarSetInteger("gSound.MuteInBackground", 0);
            CVarSetInteger("gSound.Delay", 0);
            changed = true;
        }
        Text(lx + 104, by + 7, "Stereo or mono: the game's own Options menu.", gFonts.small, Theme::dim);
        if (changed) {
            Port::ApplySoundSettings();
            CVarSave();
        }
    }

    // Cheats (cheats.h, GitHub issue #203, as in Plethron): battle cheats ticked per player, GameShark codes per Transfer
    // Pak. All off by default; kept as port settings (gCheats.*), never in the N64 save. Shown in place of the player
    // cards.
    void CheatsPanel(float x, float y, float w, float h) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(P(x, y), P(x + w, y + h), Hex(Theme::card), 8 * mScale);
        dl->AddRect(P(x, y), P(x + w, y + h), Hex(Theme::cardBorder), 8 * mScale);
        Text(x + 14, y + 14, "CHEATS", gFonts.body, Theme::text);
        Text(x + 90, y + 15, "All off unless ticked. Kept for the next start; never written to the N64 save.",
             gFonts.small, Theme::dim);
        if (!mCheatsLoaded) {
            for (int p = 0; p < 4; p++) {
                const char* codes = CVarGetString(Port::GbCheatKey(p).c_str(), "");
                snprintf(mGbCodes[p].data(), mGbCodes[p].size(), "%s", codes != nullptr ? codes : "");
            }
            mCheatsLoaded = true;
        }
        bool changed = false;
        if (Button("All off", x + w - 208, y + 9, 94, 26)) {
            Port::ClearCheats();
            for (auto& codes : mGbCodes) codes[0] = '\0';
            changed = true;
        }
        if (Button("Done", x + w - 108, y + 9, 94, 26)) {
            mCheats = false;
            mCheatsLoaded = false;
        }
        dl->AddRectFilled(P(x, y + 44), P(x + w, y + 45), Hex(Theme::cardBorder));

        // battle cheats (left): one row per cheat, a box per player
        const float lx = x + 14, cx = x + 268;
        Text(lx, y + 56, "Stadium battles", gFonts.body);
        for (int p = 0; p < 4; p++) {
            Text(cx + p * 44 + 2, y + 58, std::to_string(p + 1) + "P", gFonts.small, Theme::dim);
        }
        float ry = y + 80;
        for (int c = 0; c < PORT_CHEAT_COUNT; c++) {
            const Port::CheatInfo& info = Port::Cheat(c);
            const std::string key = std::string("gCheats.") + info.key;
            Text(lx, ry + 4, info.label, gFonts.body);
            ImGui::SetCursorScreenPos(P(lx, ry));
            ImGui::InvisibleButton((key + "##tip").c_str(), ImVec2(240 * mScale, 26 * mScale));
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", info.hint);
            int mask = CVarGetInteger(key.c_str(), 0);
            for (int p = 0; p < 4; p++) {
                bool on = (mask >> p) & 1;
                const std::string id = "##" + key + std::to_string(p);
                if (Check(id.c_str(), &on, cx + p * 44, ry)) {
                    mask = on ? (mask | (1 << p)) : (mask & ~(1 << p));
                    if (mask != 0) CVarSetInteger(key.c_str(), mask);
                    else CVarClear(key.c_str());
                    changed = true;
                }
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s for player %d", info.label, p + 1);
            }
            ry += 30;
        }
        Text(lx, ry + 6, "Players by controller port. The COM never gets them.", gFonts.small,
             Theme::dim);

        // Game Boy cheats (right): GameShark codes per Transfer Pak
        const float gx = x + 520, gw = w - 520 - 14;
        dl->AddRectFilled(P(gx - 14, y + 52), P(gx - 13, y + h - 12), Hex(Theme::cardBorder));
        Text(gx, y + 56, "Game Boy (GameShark codes)", gFonts.body);
        float gy = y + 82;
        for (int p = 0; p < 4; p++) {
            std::vector<std::string> errors;
            const auto codes = Port::ParseGbCheats(mGbCodes[p].data(), &errors);
            Text(gx, gy + 4, "Pak " + std::to_string(p + 1), gFonts.body);
            ImGui::SetCursorScreenPos(P(gx + 56, gy));
            ImGui::SetNextItemWidth((gw - 56) * mScale);
            if (gFonts.body != nullptr) ImGui::PushFont(gFonts.body);
            ImGui::SetWindowFontScale(mScale);
            const std::string id = "##gbcodes" + std::to_string(p);
            if (ImGui::InputTextWithHint(id.c_str(), "01VVLLHH codes, separated by spaces", mGbCodes[p].data(), mGbCodes[p].size(),
                                         ImGuiInputTextFlags_CharsUppercase)) {
                if (mGbCodes[p][0] != '\0') CVarSetString(Port::GbCheatKey(p).c_str(), mGbCodes[p].data());
                else CVarClear(Port::GbCheatKey(p).c_str());
                changed = true;
            }
            ImGui::SetWindowFontScale(1.0f);
            if (gFonts.body != nullptr) ImGui::PopFont();
            NavItem();
            std::string status;
            uint32_t color = Theme::dim;
            if (!errors.empty()) {
                status = "Not used: " + errors[0] + (errors.size() > 1 ? " (+" + std::to_string(errors.size() - 1) + ")" : "") +
                         ". Codes are 01VVLLHH, address C000-DFFF.";
                color = Theme::red;
            } else if (!codes.empty()) {
                status = std::to_string(codes.size()) + (codes.size() == 1 ? " code" : " codes") +
                         " for the cartridge in Transfer Pak " + std::to_string(p + 1);
            }
            if (!status.empty()) Text(gx + 56, gy + 30, status, gFonts.small, color);
            gy += 52;
        }
        Text(gx, gy + 2, "Written to the Game Boy's work RAM every frame while the GB Tower", gFonts.small, Theme::red);
        Text(gx, gy + 18, "runs that cartridge. If you save in the Game Boy game, what they", gFonts.small, Theme::red);
        Text(gx, gy + 34, "changed (money, items, badges...) is kept in its cartridge save.", gFonts.small, Theme::red);
        if (changed) CVarSave();
    }

    void BottomBar(float x, float y, float w, float h) {
        State& s = *mState;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(P(x, y), P(x + w, y + h), Hex(Theme::card));
        dl->AddRectFilled(P(x, y), P(x + w, y + 1), Hex(Theme::cardBorder));
        Image("n64", x + 24, y + 20, 124, 80);

        std::string romError = CheckRom(s.rom);
        Text(x + 168, y + 22, romError.empty() ? RomLabel() : (s.rom.empty() ? "No Stadium ROM" : FileName(s.rom)),
             gFonts.game);
        if (romError.empty()) {
            dl->AddCircleFilled(P(x + 406, y + 33), 4 * mScale, Hex(Theme::green));
            Text(x + 414, y + 26, "ROM OK", gFonts.body, Theme::green);
        } else {
            dl->AddCircleFilled(P(x + 406, y + 33), 4 * mScale, Hex(Theme::red));
            Text(x + 414, y + 26, romError, gFonts.body, Theme::red);
        }
        if (Button(s.rom.empty() ? "Load ROM" : "Change", x + 164, y + 56, 76, 26)) {
            Pick(&s.rom, false, kRomFilter, 2);
        }
        std::string saveName = "Save: " + FileName(s.save);
        if (saveName.size() > 30) saveName = saveName.substr(0, 27) + "...";
        Text(x + 250, y + 61, saveName, gFonts.small, Theme::dim);
        if (Button("Import save", x + 450, y + 56, 100, 26)) {
            Pick(&s.save, false, kSaveFilter, 2, s.save, true);
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Import a raw N64 Stadium cartridge save. A working copy is saved beside the launcher; the original is kept.");
        if (s.debug) {
            static bool sTestClicked = false; // test hook: PORT_LAUNCHER_TEST_SAVE_EDITOR=1 clicks it once
            if (Button("Save editor", x + 556, y + 56, 96, 26) ||
                (!sTestClicked && getenv("PORT_LAUNCHER_TEST_SAVE_EDITOR") != nullptr && (sTestClicked = true))) {
                OpenSaveEditor(s);
                if (getenv("PORT_LAUNCHER_TEST_SAVE_EDITOR") != nullptr) {
                    fprintf(stderr, "[launcher] save editor: %s\n", gSaveEditor.IsOpen() ? "open" : gEditorStatus.c_str());
                }
            }
        }
        // cheats (Debug, beside Save editor; also whenever one is set, so a cheat is never on unseen): the cheats panel
        const bool cheatsSet = Port::AnyCheatSet();
        if (s.debug || cheatsSet) {
            const uint32_t on = cheatsSet ? 0x8A5A12 : Theme::button; // amber while a cheat is set
            if (ColorButton(mCheats ? "Players" : "Cheats", x + 658, y + 56, 64, 26, mCheats ? Theme::button : on,
                            mCheats || !cheatsSet ? Theme::buttonHover : 0xA06A1A)) {
                mCheats = !mCheats;
                mGraphics = mControls = mTools = mSound = false;
                mEnhancements = mStatDifficulty = mRestored = mMewtwoRival = false;
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip(cheatsSet ? "Cheats are on (they are kept for the next start). Click to see or turn them off."
                                            : "Battle cheats for each player and Game Boy GameShark codes (all off)");
            }
        }
        if (s.debug && !gEditorStatus.empty()) {
            Text(x + 728, y + 61, gEditorStatus, gFonts.small, Theme::dim);
        }
        Check("Debug", &s.debug, x + 164, y + 88);
        if (Button(mSound ? "Players" : "Sound", x + 234, y + 86, 96, 26)) {
            mSound = !mSound;
            mGraphics = mControls = mTools = mCheats = false;
            mEnhancements = mStatDifficulty = mRestored = mMewtwoRival = false;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Volume of music, sound effects, voices and the Game Boy; mute in the background");
        }
        if (Button(mGraphics ? "Players" : "Graphics", x + 340, y + 86, 100, 26)) {
            mGraphics = !mGraphics;
            mEnhancements = mStatDifficulty = mRestored = mMewtwoRival = false;
            mControls = mTools = mSound = mCheats = false;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Resolution, anti-aliasing, VSync, Smooth motion; a preset for slow graphics chips");
        }
        if (Button(mControls ? "Players" : "Controls", x + 450, y + 86, 100, 26)) {
            mControls = !mControls;
            mGraphics = mTools = mSound = mCheats = false;
            mEnhancements = mStatDifficulty = mRestored = mMewtwoRival = false;
        }
        if (Button(mEnhancements ? "Players" : "Enhancements", x + 560, y + 86, 124, 26)) {
            const bool open = !mEnhancements;
            mEnhancements = open;
            mStatDifficulty = mRestored = mMewtwoRival = false;
            mGraphics = mControls = mTools = mSound = mCheats = false;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Optional additions to the game from hippodrome-utils (on by default; each can be turned off),\n"
                              "and content restored from other Stadium releases");
        }
        // the game picture's shape (the rest of the window gets black bars)
        Text(x + 700, y + 91, "Screen", gFonts.small, Theme::dim);
        for (int a = 0; a < 2; a++) {
            const bool on = s.aspect == a;
            if (ColorButton(a == 0 ? "4:3" : "16:9", x + 744 + a * 56, y + 86, 52, 26, on ? 0x23406B : Theme::button,
                            on ? 0x23406B : Theme::buttonHover)) {
                s.aspect = a;
                mChanged = true;
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip(a == 0 ? "The N64's picture shape" : "Widescreen: 3D scenes show more at the sides");
            }
        }

        // the renderer (from the next start): cycles through the ones this build has
        {
            const int active = ActiveRenderer();
            const bool pending = s.renderer != active;
            const std::string label = std::string("Renderer: ") + RendererName(s.renderer);
            if (ColorButton(label.c_str(), x + 716, y + 16, 128, 24, pending ? 0x23406B : Theme::button,
                            pending ? 0x23406B : Theme::buttonHover)) {
                const std::vector<int> ids = Renderers();
                auto it = std::find(ids.begin(), ids.end(), s.renderer);
                s.renderer = it == ids.end() || it + 1 == ids.end() ? ids.front() : *(it + 1);
                mChanged = true;
            }
            if (ImGui::IsItemHovered()) {
                std::string tip = "The graphics API the game draws with. A change applies the next time the game starts.";
                if (mRendererFailed != 0 && s.renderer == mRendererFailed) {
                    tip = std::string(RendererName(mRendererFailed)) + " could not start on this computer (no driver for "
                          "it): the game uses " + RendererName(active) + ".";
                } else if (pending) {
                    tip += std::string("\nNow: ") + RendererName(active) + ".";
                }
                ImGui::SetTooltip("%s", tip.c_str());
            }
            if (pending) {
                const std::string status = std::string("Active: ") + RendererName(active);
                Text(x + 716, y + 43, status.c_str(), gFonts.small, Theme::dim);
                if (mRendererFailed == s.renderer) {
                    Text(x + 716, y + 63, "Selected unavailable", gFonts.small, Theme::dim);
                }
#ifdef _WIN32
                if (mRendererFailed != s.renderer &&
                    Button("Restart and apply", x + 716, y + 60, 128, 22, gFonts.small)) {
                    *mRestart = true;
                }
#endif
            }
        }

        // PLAY: green, rounded, white border
        ImGui::BeginDisabled(!romError.empty());
        ImGui::PushStyleColor(ImGuiCol_Button, HexV(Theme::green));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertU32ToFloat4(Hex(0x37B24D)));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImGui::ColorConvertU32ToFloat4(Hex(0x268A39)));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 8 * mScale);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 2 * mScale);
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1, 1, 1, 0.85f));
        if (Button("PLAY", x + w - 206, y + 12, 182, 66, gFonts.play)) {
            RequestPlay(s);
        }
        ImGui::PopStyleColor(5);
        ImGui::PopStyleVar(2);
        ImGui::EndDisabled();
        Check("Auto-play", &s.autoPlay, x + w - 158, y + 86);
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip("Start the game directly next time (hold Shift while starting to see this launcher)");
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Enter) && romError.empty() && !mControls && !mTools && !mGraphics && !mSound && !mEnhancements && !mCheats) {
            RequestPlay(s);
        }
        (void)mQuit;
    }

    // ---- handheld layout ----

    // The last ImGui item as a gamepad focus target: true when it has the focus and A was pressed this frame.
    bool NavItem() {
        if (!Handheld()) {
            return false;
        }
        const int index = (int)mNavItems.size();
        mNavItems.push_back({ ImGui::GetItemRectMin(), ImGui::GetItemRectMax() });
        if (index != mFocus || mCapture >= 0) {
            return false;
        }
        if ((ImGui::GetCurrentWindow()->Flags & ImGuiWindowFlags_ChildWindow) && !ImGui::IsItemVisible())
            ImGui::SetScrollHereY(0.5f);
        const ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
        const float pad = 3 * mScale;
        ImGui::GetWindowDrawList()->AddRect(ImVec2(a.x - pad, a.y - pad), ImVec2(b.x + pad, b.y + pad),
                                            Hex(Theme::players[0]), 8 * mScale, 0, 3 * mScale);
        return mNavAccept;
    }

    // Moves the focus to the nearest item in the pressed direction (last frame's item rectangles); presses repeat
    // while held. A presses the focused item (NavItem), B leaves the page.
    void NavBeginFrame() {
        NavInput in = ReadNavInput();
        auto edge = [](bool now, bool& was) {
            bool pressed = now && !was;
            was = now;
            return pressed;
        };
        mNavAccept = edge(in.accept, mWasAccept) && mCapture < 0;
        mNavBack = edge(in.back, mWasBack) && mCapture < 0;
        int dx = in.left ? -1 : in.right ? 1 : 0, dy = in.up ? -1 : in.down ? 1 : 0;
        auto now = std::chrono::steady_clock::now();
        bool move = false;
        if (dx != 0 || dy != 0) {
            if (dx != mHeldDx || dy != mHeldDy) {
                move = true;
                mRepeatAt = now + std::chrono::milliseconds(400);
            } else if (now >= mRepeatAt) {
                move = true;
                mRepeatAt = now + std::chrono::milliseconds(130);
            }
        }
        mHeldDx = dx;
        mHeldDy = dy;
        if (mFocusReset) { // no focus this frame; NavEndFrame picks the default the new view named
            mFocusReset = false;
            mFocus = -1;
            mNavPrev.clear();
            move = false;
        }
        if (mNavPrev.empty()) {
            mFocus = -1; // (the page's items are not known before its first frame)
        } else if (mFocus < 0 || mFocus >= (int)mNavPrev.size()) {
            mFocus = mDefaultFocus;
        }
        if (move && mCapture < 0 && mFocus >= 0 && mFocus < (int)mNavPrev.size()) {
            auto center = [](const NavRect& r) { return ImVec2((r.min.x + r.max.x) / 2, (r.min.y + r.max.y) / 2); };
            ImVec2 c = center(mNavPrev[mFocus]);
            float best = 1e30f;
            int bestIndex = -1;
            for (int i = 0; i < (int)mNavPrev.size(); i++) {
                ImVec2 o = center(mNavPrev[i]);
                float along = dx != 0 ? (o.x - c.x) * dx : (o.y - c.y) * dy;
                float across = dx != 0 ? std::fabs(o.y - c.y) : std::fabs(o.x - c.x);
                if (i == mFocus || along <= 1.0f) {
                    continue;
                }
                float score = along + 2.0f * across; // straight ahead first
                if (score < best) {
                    best = score;
                    bestIndex = i;
                }
            }
            if (bestIndex >= 0) {
                mFocus = bestIndex;
            }
        }
        mNavItems.clear();
    }

    void NavEndFrame() {
        mNavPrev = mNavItems;
        if (mFocus < 0 && !mNavPrev.empty()) {
            mFocus = mDefaultFocus;
        }
    }

    void GoToPage(int page) {
        mPage = page;
        mControls = page == kPageControls;
        mGraphics = page == kPageGraphics;
        mSound = page == kPageSound;
        mCheats = page == kPageCheats;
        mFocus = -1; // the page's default item
        mNavItems.clear();
    }

    void DrawHandheld() {
        NavBeginFrame();
        Tools();
        if (mNavBack && mPage != kPageHome) {
            mTools = false;
            GoToPage(kPageHome);
            mNavBack = false;
        }
        if ((mPage == kPageControls && !mControls) || (mPage == kPageGraphics && !mGraphics) ||
            (mPage == kPageSound && !mSound) || (mPage == kPageCheats && !mCheats)) { // the panel's Done button
            GoToPage(kPageHome);
        }
        if (mPage == kPageSaveEditor) {
            if (mNavBack) { // B: out of a picker or the Pokémon dialog first, then close (asking about unsaved edits)
                gSaveEditor.Back();
                mNavBack = false;
            }
            if (!gSaveEditor.IsOpen()) {
                GoToPage(kPageHome);
            }
        } else if (gSaveEditor.IsOpen()) { // opened from a Transfer Pak card
            GoToPage(kPageSaveEditor);
            mFocusReset = true;
        }
        ImDrawList* dl = ImGui::GetWindowDrawList();
        Text(24, 14, "stadion", gFonts.title);
        const char* pageName = mPage == kPageTransferPak ? "Transfer Pak" : mPage == kPageControls ? "Controls"
                               : mPage == kPageGraphics ? "Graphics" : mPage == kPageSound ? "Sound"
                               : mPage == kPageTools ? "Files & help" : mPage == kPageSaveEditor ? "Save editor"
                               : mPage == kPageCheats ? "Cheats" : "";
        Text(220, 17, pageName, gFonts.body, Theme::dim);
        dl->AddRectFilled(P(0, 50), P(DesignW(), 51), Hex(Theme::cardBorder));

        if (mPage == kPageSaveEditor) {
            mDefaultFocus = 0; // (the editor names its own: the current section)
            EditorPanel(16, 62, DesignW() - 32, 438);
        } else if (mPage == kPageTools) {
            ToolsPanel(16, 62, DesignW() - 32, 430);
            mDefaultFocus = 2; // Check again (0: the header's Files & help, 1: Done)
        } else if (mPage == kPageTransferPak) {
            for (int i = 0; i < 4; i++) {
                PlayerCard(i, 16 + i * (222 + 14), 62, 222, 366);
            }
            mDefaultFocus = 0;
            if (Button("Back", 16, 444, 160, 48, gFonts.game)) {
                GoToPage(kPageHome);
            }
        } else if (mPage == kPageGraphics || mPage == kPageSound) {
            if (mPage == kPageGraphics) GraphicsPanel(16, 62, DesignW() - 32, 366);
            else SoundPanel(16, 62, DesignW() - 32, 366);
            mDefaultFocus = 2; // the first setting (0: the header's Files & help, 1: Done)
            if (Button("Back", 16, 444, 160, 48, gFonts.game)) {
                GoToPage(kPageHome);
            }
        } else if (mPage == kPageCheats) {
            CheatsPanel(16, 62, DesignW() - 32, 366);
            mDefaultFocus = 2; // the first cheat (0: All off, 1: Done)
            if (Button("Back", 16, 444, 160, 48, gFonts.game)) {
                GoToPage(kPageHome);
            }
        } else if (mPage == kPageControls) {
            ControlsPanel(16, 62, DesignW() - 32, 366);
            mDefaultFocus = 0;
            ImGui::BeginDisabled(mCapture >= 0);
            if (Button("Back", 16, 444, 160, 48, gFonts.game)) {
                GoToPage(kPageHome);
            }
            ImGui::EndDisabled();
        } else {
            HandheldHome();
        }
        Text(24, 512, mPage == kPageHome ? "A  select     D-pad  move     touch works too"
                                         : "A  select     D-pad  move     B  back",
             gFonts.small, Theme::dim);
        NavEndFrame();
    }

    void HandheldHome() {
        State& s = *mState;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        // the Stadium cartridge: picture, ROM and save
        const float cx = 24, cy = 66, cw = 440, ch = 426;
        dl->AddRectFilled(P(cx, cy), P(cx + cw, cy + ch), Hex(Theme::card), 10 * mScale);
        dl->AddRect(P(cx, cy), P(cx + cw, cy + ch), Hex(Theme::cardBorder), 10 * mScale);
        Image("stadion", cx + (cw - 190) / 2, cy + 20, 190, 190);
        std::string romError = CheckRom(s.rom);
        Text(cx + 24, cy + 228, romError.empty() ? RomLabel() : (s.rom.empty() ? "No Stadium ROM" : FileName(s.rom)),
             gFonts.title);
        dl->AddCircleFilled(P(cx + 30, cy + 272), 5 * mScale, Hex(romError.empty() ? Theme::green : Theme::red));
        Text(cx + 42, cy + 263, romError.empty() ? "ROM OK" : romError, gFonts.game, romError.empty() ? Theme::green : Theme::red);
        std::string saveName = "Save: " + FileName(s.save);
        if (saveName.size() > 40) saveName = saveName.substr(0, 37) + "...";
        Text(cx + 24, cy + 296, saveName, gFonts.body, Theme::dim);
        if (Button(s.rom.empty() ? "Load ROM" : "Change ROM", cx + 24, cy + 340, 190, 56, gFonts.game)) {
            Pick(&s.rom, false, kRomFilter, 2);
        }
        if (Button("Import save", cx + cw - 214, cy + 340, 190, 56, gFonts.game)) {
            Pick(&s.save, false, kSaveFilter, 2, s.save, true);
        }

        // PLAY (the default focus: A starts the game right away)
        const float rx = 488, rw = DesignW() - 24 - rx;
        ImGui::BeginDisabled(!romError.empty());
        ImGui::PushStyleColor(ImGuiCol_Button, HexV(Theme::green));
        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImGui::ColorConvertU32ToFloat4(Hex(0x37B24D)));
        ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImGui::ColorConvertU32ToFloat4(Hex(0x268A39)));
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1, 1, 1, 1));
        ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 10 * mScale);
        ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 2 * mScale);
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(1, 1, 1, 0.85f));
        mDefaultFocus = (int)mNavItems.size();
        if (Button("PLAY", rx, cy, rw, 150, gFonts.play) && romError.empty()) {
            RequestPlay(s);
        }
        ImGui::PopStyleColor(5);
        ImGui::PopStyleVar(2);
        ImGui::EndDisabled();
        if (!romError.empty()) {
            mDefaultFocus = -1; // (set below: the ROM button)
        }

        // options, two per row
        const float bw = (rw - 14) / 2, bh = 60;
        float y = cy + 170;
        int on = 0;
        for (const GbSlot& g : s.gb) on += g.enabled && !g.rom.empty();
        std::string pak = "Transfer Pak · " + (on == 0 ? std::string("off") : std::to_string(on) + " on");
        if (Button(pak.c_str(), rx, y, bw, bh, gFonts.game)) {
            GoToPage(kPageTransferPak);
        }
        if (Button("Controls", rx + bw + 14, y, bw, bh, gFonts.game)) {
            GoToPage(kPageControls);
        }
        y += bh + 14;
        if (Button("Graphics", rx, y, bw, bh, gFonts.game)) {
            GoToPage(kPageGraphics);
        }
        if (Button(CVarGetInteger("gSound.On", 1) != 0 ? "Sound" : "Sound · off", rx + bw + 14, y, bw, bh, gFonts.game)) {
            GoToPage(kPageSound);
        }
        y += bh + 14;
        // what Graphics is set to, at a glance
        const Port::ResolutionSetting r = Port::GetResolutionSetting();
        const int cur = ResIndex(r);
        const std::string res = cur >= 0 ? Port::ResolutionLabel(kResEntries[cur].mode, kResEntries[cur].value) : "Custom";
        Text(rx + 4, y + 8, std::string("Screen ") + (s.aspect == 1 ? "16:9" : "4:3") + "  ·  " + res + "  ·  Smooth motion " +
                                (s.smooth ? "on" : "off"), gFonts.small, Theme::dim);
        Text(rx + 4, y + 28, "Save editor, setup check and exports: Files & help.", gFonts.small, Theme::dim);
        if (mDefaultFocus < 0) {
            mDefaultFocus = 0; // no valid ROM: the first item, Load ROM
        }
    }

    struct NavRect {
        ImVec2 min, max;
    };
    static constexpr int kPageHome = 0, kPageTransferPak = 1, kPageControls = 2, kPageTools = 3, kPageSaveEditor = 4,
                         kPageGraphics = 5, kPageSound = 6, kPageCheats = 7;
    int mPage = kPageHome;
    std::vector<NavRect> mNavItems, mNavPrev; // this frame's and last frame's focus targets, in drawing order
    int mFocus = -1, mDefaultFocus = 0;
    bool mFocusReset = false; // the save editor changed its view: the new view's default focus
    bool mNavAccept = false, mNavBack = false, mWasAccept = true, mWasBack = true; // (held at start: not a press)
    int mHeldDx = 0, mHeldDy = 0;
    std::chrono::steady_clock::time_point mRepeatAt;

    State* mState;
    bool* mPlay;
    bool* mQuit;
    bool* mRestart;
    Fast::Fast3dGui* mGui;
    std::shared_ptr<Ship::Window> mWindow;
    bool mControls = false; // the controls panel instead of the player cards
    bool mGraphics = false; // the graphics panel instead of the player cards
    Port::GpuFacts mGpu;     // the graphics chip (Recommended)
    bool mGpuKnown = false;
    Port::GraphicsPick mPick;
    bool mEnhancements = false;   // in the graphics panel: the enhancements page
    bool mStatDifficulty = false; // in the enhancements page: the Stat Exp difficulty page
    bool mRestored = false;       // in the enhancements page: the restored content page
    bool mMewtwoRival = false;    // in the enhancements page: Harder vs Mewtwo and the rival fix
    bool mSound = false;    // the sound panel instead of the player cards
    bool mCheats = false;   // the cheats panel instead of the player cards
    bool mCheatsTestOpened = false;
    bool mCheatsLoaded = false; // the code fields hold the settings (read when the panel opens)
    std::array<std::array<char, 512>, 4> mGbCodes{};
    bool mSoundTestOpened = false;
    bool mGraphicsTestOpened = false;
    int mPort = 0;          // whose controls it shows
    int mCapture = -1;      // the input (kInputs) waiting for a key or controller input, -1: none
    std::string mCaptureId; // the binding it replaces ("": adds one)
    bool mArmed = false;    // the inputs held when the capture started were released
    float mScale = 1.0f, mPixelDensity = 1.0f;
    ImVec2 mOrigin;
    bool mChanged = false;
};

// Test hook: PORT_LAUNCHER_SCRIPT=<file> drives the launcher with ImGui input, one command per line:
//   <frame> click <x> <y>   left click at design coordinates (the 1060x556 layout; 960x540 handheld)
//   <frame> move <x> <y>    <frame> wheel <dy>
//   <frame> text <string>   typed characters      <frame> key <name>   Enter, Escape, Tab, Backspace, Up, Down,
//                                                                       Left, Right, Ctrl+S, Ctrl+A
//   <frame> shot <file.ppm> the picture (saved twice: Metal reads the screen back a frame late)
//   <frame> quit
// It goes through ImGui's input queue like the mouse and keyboard, so it checks the real controls (also under Wine).
struct ScriptStep {
    int frame;
    std::string cmd, arg;
};

std::vector<ScriptStep> LoadScript(const char* path) {
    std::vector<ScriptStep> steps;
    std::ifstream f(fs::u8path(path));
    std::string line;
    while (std::getline(f, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        ScriptStep st{};
        size_t a = line.find(' ');
        if (a == std::string::npos) continue;
        st.frame = atoi(line.substr(0, a).c_str());
        size_t b = line.find(' ', a + 1);
        st.cmd = line.substr(a + 1, b == std::string::npos ? std::string::npos : b - a - 1);
        st.arg = b == std::string::npos ? "" : line.substr(b + 1);
        steps.push_back(st);
    }
    return steps;
}

// returns true for quit
bool RunScriptStep(const ScriptStep& st) {
    ImGuiIO& io = ImGui::GetIO();
    ImGuiViewport* vp = ImGui::GetMainViewport();
    const float designH = Handheld() ? kHandheldH : kH;
    const float scale = std::min(vp->Size.x / DesignW(), vp->Size.y / designH);
    auto pos = [&](const std::string& arg) {
        float x = 0, y = 0;
        sscanf(arg.c_str(), "%f %f", &x, &y);
        return ImVec2(vp->Pos.x + (vp->Size.x - DesignW() * scale) / 2 + x * scale, vp->Pos.y + (vp->Size.y - designH * scale) / 2 + y * scale);
    };
    if (st.cmd == "click" || st.cmd == "move") {
        ImVec2 p = pos(st.arg);
        io.AddMousePosEvent(p.x, p.y);
        if (st.cmd == "click") {
            io.AddMouseButtonEvent(0, true);
            io.AddMouseButtonEvent(0, false);
        }
    } else if (st.cmd == "wheel") {
        io.AddMouseWheelEvent(0, (float)atof(st.arg.c_str()));
    } else if (st.cmd == "text") {
        io.AddInputCharactersUTF8(st.arg.c_str());
    } else if (st.cmd == "key") {
        static const std::pair<const char*, ImGuiKey> keys[] = {
            { "Enter", ImGuiKey_Enter }, { "Escape", ImGuiKey_Escape }, { "Tab", ImGuiKey_Tab },
            { "Backspace", ImGuiKey_Backspace }, { "Up", ImGuiKey_UpArrow }, { "Down", ImGuiKey_DownArrow },
            { "Left", ImGuiKey_LeftArrow }, { "Right", ImGuiKey_RightArrow }, { "S", ImGuiKey_S }, { "A", ImGuiKey_A },
        };
        std::string name = st.arg;
        const bool ctrl = name.rfind("Ctrl+", 0) == 0;
        if (ctrl) name = name.substr(5);
        for (auto [n, k] : keys) {
            if (name == n) {
                if (ctrl) io.AddKeyEvent(ImGuiMod_Ctrl, true);
                io.AddKeyEvent(k, true);
                io.AddKeyEvent(k, false);
                if (ctrl) io.AddKeyEvent(ImGuiMod_Ctrl, false);
            }
        }
    } else if (st.cmd == "vpad") { // the test pad (PORT_TEST_UNKNOWN_PAD): press button N, "-" releases
        Port::PressTestPad(st.arg == "-" ? -1 : atoi(st.arg.c_str()));
    } else if (st.cmd == "quit") {
        return true;
    }
    return false;
}

} // namespace

namespace Port {

// The launcher's game-size font (16 px, ♀ / ♂ included) for the port's own windows during play (the summary bars,
// the trainer memory screen), in the largest raster not bigger than `pixels`, the smallest size the caller draws: text
// drawn smaller than its raster loses one-pixel strokes (a '-' vanished), drawn larger it only softens. nullptr
// before the launcher (or EnsureGameFonts) has built its fonts.
ImFont* CardFont(float pixels) {
    if (gFontSets.empty()) return nullptr;
    const FontSet* best = &gFontSets.front(); // (the smallest: the sets are in increasing order)
    for (const FontSet& set : gFontSets) {
        if (16.0f * set.rasterScale <= pixels * 1.05f && set.rasterScale > best->rasterScale) best = &set;
    }
    return best->fonts.game;
}

void EnsureGameFonts() {
    if (gFontSets.empty()) {
        LoadFonts(Load());
    }
}

std::string RunLauncher(const std::shared_ptr<Fast::Fast3dWindow>& window, bool& restart) {
    State state = Load();
    bool play = false, quit = false;

    // start directly: the stored ROM, unless Shift is held (or it is no longer valid)
    window->HandleEvents();
    bool shift = (SDL_GetModState() & SDL_KMOD_SHIFT) != 0;
#if defined(_WIN32)
    // DirectX uses a native Win32 window, so SDL does not receive its keyboard events.
    shift = shift || (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
#endif
    // (the handheld layout has no Auto-play: without a Shift key there would be no way back to the launcher)
    if (!(state.autoPlay && !shift && getenv("PORT_FORCE_LAUNCHER") == nullptr && !Handheld() && CheckRom(state.rom).empty() &&
          [&] { const auto c = CheckLauncherFiles(fs::u8path(Ship::Context::GetAppDirectoryPath()), state.save, PreflightSlots(state));
                return c.errors.empty() && c.warnings.empty(); }())) {
        // Give the launcher its own readable window and restore the game size on Play.
        SDL_Window* sdl = MainWindow();
        int gameW = 0, gameH = 0;
        const float launcherHeight = Handheld() ? kHandheldH : kH;
        if (sdl != nullptr && !window->IsFullscreen()) {
            SDL_GetWindowSize(sdl, &gameW, &gameH);
            float scale = SDL_GetWindowDisplayScale(sdl) / std::max(1.0f, SDL_GetWindowPixelDensity(sdl));
            SDL_Rect usable{};
            if (SDL_GetDisplayUsableBounds(SDL_GetDisplayForWindow(sdl), &usable)) {
                scale = std::min({scale, (usable.w - 32) / DesignW(), (usable.h - 80) / launcherHeight});
            }
            if (scale > 0) {
                SDL_SetWindowSize(sdl, int(std::round(DesignW() * scale)), int(std::round(launcherHeight * scale)));
                SDL_SetWindowPosition(sdl, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
            }
            SDL_SetWindowTitle(sdl, "stadion — Launcher");
        }
#ifdef _WIN32
        HWND nativeWindow = nullptr;
        RECT gameRect{};
        if (sdl == nullptr && !window->IsFullscreen()) {
            nativeWindow = static_cast<HWND>(ImGui::GetMainViewport()->PlatformHandleRaw);
            MONITORINFO monitor{sizeof(monitor)};
            if (nativeWindow && GetWindowRect(nativeWindow, &gameRect) &&
                GetMonitorInfoW(MonitorFromWindow(nativeWindow, MONITOR_DEFAULTTONEAREST), &monitor)) {
                using GetWindowDpi = UINT (WINAPI*)(HWND);
                const auto getWindowDpi = reinterpret_cast<GetWindowDpi>(
                    GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"));
                const UINT dpi = getWindowDpi ? getWindowDpi(nativeWindow) : 96;
                RECT client{};
                GetClientRect(nativeWindow, &client);
                const int frameWidth = (gameRect.right - gameRect.left) - client.right;
                const int frameHeight = (gameRect.bottom - gameRect.top) - client.bottom;
                const RECT& work = monitor.rcWork;
                const float scale = std::min({dpi / 96.0f,
                    (work.right - work.left - frameWidth) / DesignW(),
                    (work.bottom - work.top - frameHeight) / launcherHeight});
                if (scale > 0) {
                    const int width = int(std::round(DesignW() * scale)) + frameWidth;
                    const int height = int(std::round(launcherHeight * scale)) + frameHeight;
                    SetWindowPos(nativeWindow, nullptr, work.left + (work.right - work.left - width) / 2,
                                 work.top + (work.bottom - work.top - height) / 2, width, height,
                                 SWP_NOZORDER | SWP_NOACTIVATE);
                }
            } else {
                nativeWindow = nullptr;
            }
        }
#endif
        LoadFonts(state); // add the launcher fonts before the first frame builds the atlas
        auto gui = std::dynamic_pointer_cast<Fast::Fast3dGui>(window->GetGui());
        // the controller deck, for the controls panel (the game's osContInit sets it up again, which is harmless)
        static uint8_t controllerBits;
        static OSContStatus controllerStatus[MAXCONTROLLERS];
        osContInit(nullptr, &controllerBits, controllerStatus);
        auto launcher = std::make_shared<LauncherWindow>(&state, &play, &quit, &restart, gui.get(), window);
        launcher->Init();
        launcher->Show();
        window->GetGui()->AddGuiWindow(launcher);
        static Gfx empty[1];
        gSPEndDisplayList(&empty[0]);
        // test hook: PORT_LAUNCHER_PLAY_AFTER=<frames> presses PLAY after that many frames (when the ROM is valid)
        const char* playAfter = getenv("PORT_LAUNCHER_PLAY_AFTER");
        // PORT_TRACE_PACING=1: launcher frames more than 40 ms apart
        static const bool tracePacing = getenv("PORT_TRACE_PACING") != nullptr;
        auto lastFrame = std::chrono::steady_clock::now();
        if (getenv("PORT_TEST_UNKNOWN_PAD") != nullptr) Port::AttachTestPad();
        static const char* scriptPath = getenv("PORT_LAUNCHER_SCRIPT");
        std::vector<ScriptStep> script = scriptPath != nullptr ? LoadScript(scriptPath) : std::vector<ScriptStep>{};
        for (int frame = 0; !play && !quit && !restart && window->IsRunning(); frame++) {
            window->HandleEvents();
            Port::DebugMinimize((unsigned long long)frame); // test hook: PORT_DEBUG_MINIMIZE
            for (const ScriptStep& st : script) {
                if (st.frame == frame) quit |= RunScriptStep(st);
                if (st.cmd == "shot" && (st.frame == frame - 1 || st.frame == frame - 2)) Port::SaveScreen(st.arg.c_str());
            }
            window->DrawAndRunGraphicsCommands(empty, {});
            auto now = std::chrono::steady_clock::now();
            if (tracePacing && frame > 0 && now - lastFrame > std::chrono::milliseconds(40)) {
                fprintf(stderr, "[launcher] frame %d came %.0f ms after the last\n", frame,
                        std::chrono::duration<double, std::milli>(now - lastFrame).count());
            }
            lastFrame = now;
            if (playAfter != nullptr && frame >= atoi(playAfter) && CheckRom(state.rom).empty() && ReadyToPlay(state)) {
                play = true;
            }
            // test hook: PORT_LAUNCHER_SHOT=<file.ppm> saves the launcher's picture at frame 60 and closes it
            static const char* shot = getenv("PORT_LAUNCHER_SHOT");
            if (shot != nullptr && frame >= 58) { // (Metal reads the screen back a frame late)
                Port::SaveScreen(shot);
                quit = frame >= 60;
            }
        }
        window->GetGui()->RemoveGuiWindow(launcher->GetName());
        Store(state);
        gSaveEditor.Close(); // (unsaved edits are dropped with the window, as the browser page did)
        if (!play || restart) {
            return "";
        }
#ifdef _WIN32
        if (nativeWindow && !window->IsFullscreen()) {
            SetWindowPos(nativeWindow, nullptr, gameRect.left, gameRect.top,
                         gameRect.right - gameRect.left, gameRect.bottom - gameRect.top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
        }
#endif
        if (sdl != nullptr && gameW > 0) {
            // a window of the chosen shape (other shapes still work, with black bars)
            if (gameH > 0) {
                gameW = state.aspect == 1 ? gameH * 16 / 9 : gameH * 4 / 3;
            }
            SDL_SetWindowSize(sdl, gameW, gameH);
            SDL_SetWindowPosition(sdl, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
            SDL_SetWindowTitle(sdl, "stadion");
        }
        // Graphics > Display: the game window windowed or fullscreen (the launcher kept its own window)
        if (auto config = window->GetContext()->GetChildren().GetFirst<Ship::Config>()) {
            const bool full = config->GetBool("Window.Fullscreen.Enabled", false);
            if (full != window->IsFullscreen()) {
                window->SetFullscreen(full);
            }
        }
    }

    // the choices go to the game the way the command line passes them
    if (!state.save.empty()) {
        std::error_code ec;
        fs::create_directories(fs::u8path(state.save).parent_path(), ec);
        SetEnv("PORT_FLASH_FILE", state.save);
    }
    static const char* romVars[4] = { "PORT_GB_ROM", "PORT_GB_ROM2", "PORT_GB_ROM3", "PORT_GB_ROM4" };
    static const char* saveVars[4] = { "PORT_GB_SAVE", "PORT_GB_SAVE2", "PORT_GB_SAVE3", "PORT_GB_SAVE4" };
    for (int i = 0; i < 4; i++) {
        const GbSlot& g = state.gb[i];
        if (g.enabled && !g.rom.empty()) {
            SetEnv(romVars[i], g.rom);
            SetEnv(saveVars[i], GbSave(g));
        }
    }
    return state.rom;
}

void UseShipHomeDefaults() {
    if (getenv("PORT_RECORD") == nullptr) {
        SetEnv("PORT_RECORD", Ship::Context::GetPathRelativeToAppDirectory("last_input.rec"));
    }
    if (getenv("PORT_FLASH_FILE") == nullptr) { // the launcher's default save
        std::error_code ec;
        fs::create_directories(fs::u8path(DefaultSave()).parent_path(), ec);
        SetEnv("PORT_FLASH_FILE", DefaultSave());
    }
}

} // namespace Port
