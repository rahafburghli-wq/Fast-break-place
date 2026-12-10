#include "FastActions.h"

#include <pl/ModMenu.hpp>
#include <pl/Input.hpp>
#include <pl/memory/Hook.hpp>

#include <link.h>
#include <elf.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>

namespace fast_break_place {
namespace {

struct BlockPos {
    std::int32_t x;
    std::int32_t y;
    std::int32_t z;
};
struct Vec3 {
    float x;
    float y;
    float z;
};
static_assert(sizeof(BlockPos) == 12);
static_assert(sizeof(Vec3) == 12);

constexpr std::uintptr_t kSurvivalStartDestroyRva = 0x0f9a0b34;
constexpr std::uintptr_t kSurvivalStartBuildRva   = 0x0f9a0cdc;
constexpr std::uintptr_t kVersionStringRva        = 0x020936d2;

constexpr std::size_t kContinueDestroySlot = 4;
constexpr std::size_t kBuildBlockSlot = 7;
constexpr std::size_t kContinueBuildSlot = 8;

constexpr std::size_t kDestroyBlockPosOffset = 0x10;
constexpr std::size_t kOldDestroyProgressOffset = 0x20;
constexpr std::size_t kLastBuildTimeOffset = 0x88;
constexpr std::size_t kNoDestroyUntilOffset = 0x90;

constexpr std::array<std::uint8_t, 20> kExpectedBuildId{
    0xc4, 0x9c, 0xfa, 0x3e, 0x05, 0x86, 0x91, 0x04, 0xc8, 0x91,
    0x54, 0x06, 0xb8, 0x86, 0x59, 0x45, 0xb9, 0xd9, 0xc8, 0xa7
};

constexpr std::array<std::uint8_t, 8> kSurvivalMethodPrefix{
    0x08, 0x20, 0x43, 0x39, 0x68, 0x01, 0x00, 0x34
};

using StartDestroyFn = bool (*)(void*, const BlockPos&, std::uint8_t, bool&);
using ContinueDestroyFn = bool (*)(void*, const BlockPos&, std::uint8_t, const Vec3&, bool&);
using StartBuildFn = void (*)(void*, const BlockPos&, std::uint8_t, std::uint8_t);
using BuildBlockFn = bool (*)(void*, const BlockPos&, std::uint8_t, std::uint8_t, bool);
using ContinueBuildFn = void (*)(void*, const BlockPos&, std::uint8_t, std::uint8_t, float);

std::atomic_bool g_fastBreakEnabled{false};
std::atomic_bool g_fastPlaceEnabled{false};
std::atomic_bool g_modActive{false};
std::atomic_bool g_hotkeyCallbackRegistered{false};
std::atomic_bool g_hotkeyWasDown{false};
std::atomic_int g_hotkeyCode{0};

std::mutex g_hookMutex;
pl::memory::HookHandle g_startDestroyHook;
pl::memory::HookHandle g_startBuildHook;
pl::memory::HookHandle g_continueDestroyHook;
pl::memory::HookHandle g_buildBlockHook;
pl::memory::HookHandle g_continueBuildHook;

StartDestroyFn g_originalStartDestroy = nullptr;
StartBuildFn g_originalStartBuild = nullptr;
ContinueDestroyFn g_originalContinueDestroy = nullptr;
BuildBlockFn g_originalBuildBlock = nullptr;
ContinueBuildFn g_originalContinueBuild = nullptr;

std::uintptr_t g_continueDestroyTarget = 0;
std::uintptr_t g_buildBlockTarget = 0;
std::uintptr_t g_continueBuildTarget = 0;

pl::log::Logger* g_logger = nullptr;

struct LoadedImage {
    std::uintptr_t base{};
    std::uintptr_t executableBegin{};
    std::uintptr_t executableEnd{};
    bool buildIdFound{};
    std::array<std::uint8_t, 20> buildId{};
};

std::string readConfiguredHotkey(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        return "OFF";
    }

    const std::string text((std::istreambuf_iterator<char>(stream)),
                           std::istreambuf_iterator<char>());
    const auto keyPosition = text.find("\"hotkey\"");
    if (keyPosition == std::string::npos) {
        return "OFF";
    }
    const auto colon = text.find(':', keyPosition + 8);
    if (colon == std::string::npos) {
        return "OFF";
    }
    const auto quote = text.find('"', colon + 1);
    if (quote == std::string::npos) {
        return "OFF";
    }
    const auto endQuote = text.find('"', quote + 1);
    if (endQuote == std::string::npos) {
        return "OFF";
    }

    std::string value = text.substr(quote + 1, endQuote - quote - 1);
    for (char& c : value) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return value.empty() ? "OFF" : value;
}

int androidKeyCodeFor(std::string_view key) {
    if (key == "OFF" || key == "NONE") return 0;
    if (key.size() == 1 && key[0] >= 'A' && key[0] <= 'Z') {
        // Android KeyEvent.KEYCODE_A through KEYCODE_Z are 29 through 54.
        return 29 + static_cast<int>(key[0] - 'A');
    }
    if (key.size() >= 2 && key[0] == 'F') {
        int number = 0;
        for (std::size_t i = 1; i < key.size(); ++i) {
            if (key[i] < '0' || key[i] > '9') return 0;
            number = number * 10 + (key[i] - '0');
        }
        if (number >= 1 && number <= 12) {
            // Android KEYCODE_F1 through KEYCODE_F12 are 131 through 142.
            return 130 + number;
        }
    }
    if (key == "SPACE") return 62;
    if (key == "ENTER") return 66;
    if (key == "ESC") return 111;
    return 0;
}

void registerHotkeyCallbackOnce() {
    bool expected = false;
    if (!g_hotkeyCallbackRegistered.compare_exchange_strong(expected, true)) {
        return;
    }

    pl::input::registerKeyCallback([](const pl::input::KeyEvent& event) {
        if (!g_modActive.load(std::memory_order_relaxed)) {
            g_hotkeyWasDown.store(false, std::memory_order_relaxed);
            return false;
        }

        const int configuredKey = g_hotkeyCode.load(std::memory_order_relaxed);
        if (configuredKey == 0 || event.keyCode != configuredKey) {
            return false;
        }

        if (!event.isKeyDown) {
            g_hotkeyWasDown.store(false, std::memory_order_relaxed);
            return true;
        }

        if (g_hotkeyWasDown.exchange(true, std::memory_order_relaxed)) {
            return true;
        }

        // One hotkey controls both features together. Individual toggles remain
        // available in the in-game Mod Menu.
        const bool enable = !(g_fastBreakEnabled.load(std::memory_order_relaxed) ||
                              g_fastPlaceEnabled.load(std::memory_order_relaxed));
        pl::modmenu::setModuleEnabled("fast_break", enable);
        pl::modmenu::setModuleEnabled("fast_place", enable);
        return true;
    });
}

bool readBuildId(const dl_phdr_info* info, LoadedImage& image) {
    for (std::size_t i = 0; i < info->dlpi_phnum; ++i) {
        const auto& phdr = info->dlpi_phdr[i];
        if (phdr.p_type != PT_NOTE || phdr.p_memsz < sizeof(ElfW(Nhdr))) {
            continue;
        }

        const auto* cursor = reinterpret_cast<const std::uint8_t*>(
            image.base + static_cast<std::uintptr_t>(phdr.p_vaddr));
        std::size_t remaining = static_cast<std::size_t>(phdr.p_memsz);

        while (remaining >= sizeof(ElfW(Nhdr))) {
            ElfW(Nhdr) header{};
            std::memcpy(&header, cursor, sizeof(header));
            cursor += sizeof(header);
            remaining -= sizeof(header);

            const std::size_t nameSize = (static_cast<std::size_t>(header.n_namesz) + 3u) & ~3u;
            const std::size_t descSize = (static_cast<std::size_t>(header.n_descsz) + 3u) & ~3u;
            if (nameSize > remaining || descSize > remaining - nameSize) {
                break;
            }

            const auto* name = cursor;
            const auto* desc = cursor + nameSize;
            if (header.n_type == NT_GNU_BUILD_ID &&
                header.n_namesz >= 3 &&
                std::memcmp(name, "GNU", 3) == 0 &&
                header.n_descsz == image.buildId.size()) {
                std::memcpy(image.buildId.data(), desc, image.buildId.size());
                image.buildIdFound = true;
                return true;
            }

            cursor += nameSize + descSize;
            remaining -= nameSize + descSize;
        }
    }
    return image.buildIdFound;
}

int findMinecraftImage(dl_phdr_info* info, std::size_t, void* opaque) {
    auto& image = *static_cast<LoadedImage*>(opaque);
    const char* name = info->dlpi_name;
    if (!name || std::strstr(name, "libminecraftpe.so") == nullptr) {
        return 0;
    }

    image.base = static_cast<std::uintptr_t>(info->dlpi_addr);
    for (std::size_t i = 0; i < info->dlpi_phnum; ++i) {
        const auto& phdr = info->dlpi_phdr[i];
        if (phdr.p_type == PT_LOAD && (phdr.p_flags & PF_X) != 0) {
            const auto begin = image.base + static_cast<std::uintptr_t>(phdr.p_vaddr);
            const auto end = begin + static_cast<std::uintptr_t>(phdr.p_memsz);
            if (image.executableBegin == 0 || begin < image.executableBegin) {
                image.executableBegin = begin;
            }
            if (end > image.executableEnd) {
                image.executableEnd = end;
            }
        }
    }
    readBuildId(info, image);
    return 1;
}

bool inMinecraftText(std::uintptr_t address, const LoadedImage& image) {
    return image.executableBegin != 0 &&
           address >= image.executableBegin &&
           address < image.executableEnd;
}

bool validateImage(LoadedImage& image) {
    dl_iterate_phdr(findMinecraftImage, &image);
    if (image.base == 0 || image.executableBegin == 0 || !image.buildIdFound) {
        if (g_logger) g_logger->error("Fast Break/Place: libminecraftpe.so or its GNU Build ID was not found.");
        return false;
    }

    if (image.buildId != kExpectedBuildId) {
        if (g_logger) g_logger->error("Fast Break/Place: unsupported libminecraftpe.so Build ID. Hooks were not installed.");
        return false;
    }

    const auto* version = reinterpret_cast<const char*>(image.base + kVersionStringRva);
    if (std::memcmp(version, "1.26.70.03", 10) != 0) {
        if (g_logger) g_logger->error("Fast Break/Place: version marker mismatch. Hooks were not installed.");
        return false;
    }

    const auto* breakPrefix = reinterpret_cast<const std::uint8_t*>(
        image.base + kSurvivalStartDestroyRva);
    const auto* placePrefix = reinterpret_cast<const std::uint8_t*>(
        image.base + kSurvivalStartBuildRva);
    if (!inMinecraftText(reinterpret_cast<std::uintptr_t>(breakPrefix), image) ||
        !inMinecraftText(reinterpret_cast<std::uintptr_t>(placePrefix), image) ||
        std::memcmp(breakPrefix, kSurvivalMethodPrefix.data(), kSurvivalMethodPrefix.size()) != 0 ||
        std::memcmp(placePrefix, kSurvivalMethodPrefix.data(), kSurvivalMethodPrefix.size()) != 0) {
        if (g_logger) g_logger->error("Fast Break/Place: engine function signatures did not match the inspected binary.");
        return false;
    }
    return true;
}

bool installHook(std::uintptr_t target, void* detour, void** original,
                 pl::memory::HookHandle& handle) {
    if (handle.installed()) {
        return true;
    }
    void* originalAddress = nullptr;
    pl::memory::HookHandle candidate(
        reinterpret_cast<void*>(target), detour, &originalAddress,
        pl::memory::HookPriority::Normal);
    if (!candidate.installed()) {
        return false;
    }
    *original = originalAddress;
    handle = std::move(candidate);
    return true;
}

void clearNoDestroyUntil(void* gameMode) {
    if (!gameMode) {
        return;
    }
    const std::uint64_t epoch = 0;
    std::memcpy(static_cast<std::byte*>(gameMode) + kNoDestroyUntilOffset,
                &epoch, sizeof(epoch));
}

void armContinueDestroy(void* gameMode, const LoadedImage& image);
void armBuildHooks(void* gameMode, const LoadedImage& image);

bool startDestroyDetour(void* gameMode, const BlockPos& pos,
                        std::uint8_t face, bool& hasDestroyedBlock) {
    LoadedImage image{};
    if (g_fastBreakEnabled.load(std::memory_order_relaxed)) {
        dl_iterate_phdr(findMinecraftImage, &image);
        armContinueDestroy(gameMode, image);
    }

    const bool result = g_originalStartDestroy
        ? g_originalStartDestroy(gameMode, pos, face, hasDestroyedBlock)
        : false;

    if (g_fastBreakEnabled.load(std::memory_order_relaxed)) {
        clearNoDestroyUntil(gameMode);
    }
    return result;
}

bool continueDestroyDetour(void* gameMode, const BlockPos& pos,
                           std::uint8_t face, const Vec3& playerPos,
                           bool& hasDestroyedBlock) {
    const bool active = g_fastBreakEnabled.load(std::memory_order_relaxed);
    if (active && gameMode) {
        auto* bytes = static_cast<std::byte*>(gameMode);
        float oldProgress = 0.0f;
        std::memcpy(&oldProgress, bytes + kOldDestroyProgressOffset, sizeof(oldProgress));
        if (oldProgress == 0.0f) {
            std::memcpy(bytes + kDestroyBlockPosOffset, &pos, sizeof(pos));
        }
    }

    const bool result = g_originalContinueDestroy
        ? g_originalContinueDestroy(gameMode, pos, face, playerPos, hasDestroyedBlock)
        : false;

    if (active) {
        clearNoDestroyUntil(gameMode);
    }
    return result;
}

void startBuildDetour(void* gameMode, const BlockPos& pos,
                      std::uint8_t face, std::uint8_t handSlot) {
    if (g_fastPlaceEnabled.load(std::memory_order_relaxed)) {
        LoadedImage image{};
        dl_iterate_phdr(findMinecraftImage, &image);
        armBuildHooks(gameMode, image);
    }

    if (g_originalStartBuild) {
        g_originalStartBuild(gameMode, pos, face, handSlot);
    }
}

bool buildBlockDetour(void* gameMode, const BlockPos& pos,
                      std::uint8_t face, std::uint8_t handSlot,
                      bool isSimTick) {
    if (g_fastPlaceEnabled.load(std::memory_order_relaxed) && gameMode) {
        const std::uint64_t epoch = 0;
        std::memcpy(static_cast<std::byte*>(gameMode) + kLastBuildTimeOffset,
                    &epoch, sizeof(epoch));
    }

    return g_originalBuildBlock
        ? g_originalBuildBlock(gameMode, pos, face, handSlot, isSimTick)
        : false;
}

void continueBuildDetour(void* gameMode, const BlockPos& pos,
                         std::uint8_t face, std::uint8_t handSlot,
                         float buildDelayScale) {
    if (g_fastPlaceEnabled.load(std::memory_order_relaxed) && gameMode) {
        const std::uint64_t epoch = 0;
        std::memcpy(static_cast<std::byte*>(gameMode) + kLastBuildTimeOffset,
                    &epoch, sizeof(epoch));
    }

    if (g_originalContinueBuild) {
        g_originalContinueBuild(gameMode, pos, face, handSlot, buildDelayScale);
    }
}

void armContinueDestroy(void* gameMode, const LoadedImage& image) {
    if (!gameMode || image.base == 0) {
        return;
    }
    std::lock_guard lock(g_hookMutex);
    auto** vtable = *reinterpret_cast<void***>(gameMode);
    if (!vtable) {
        return;
    }
    const auto target = reinterpret_cast<std::uintptr_t>(vtable[kContinueDestroySlot]);
    if (!inMinecraftText(target, image)) {
        if (g_logger) g_logger->warn("Fast Break: continueDestroyBlock vtable target was outside libminecraftpe.so.");
        return;
    }
    if (g_continueDestroyHook.installed()) {
        if (target != g_continueDestroyTarget && g_logger) {
            g_logger->warn("Fast Break: another GameMode implementation was encountered; leaving its hook unchanged.");
        }
        return;
    }

    void* original = nullptr;
    pl::memory::HookHandle candidate(
        reinterpret_cast<void*>(target),
        reinterpret_cast<void*>(continueDestroyDetour),
        &original,
        pl::memory::HookPriority::Normal);
    if (candidate.installed()) {
        g_originalContinueDestroy = reinterpret_cast<ContinueDestroyFn>(original);
        g_continueDestroyTarget = target;
        g_continueDestroyHook = std::move(candidate);
        if (g_logger) g_logger->info("Fast Break: hooked SurvivalMode::continueDestroyBlock.");
    } else if (g_logger) {
        g_logger->error("Fast Break: could not hook continueDestroyBlock.");
    }
}

void armBuildHooks(void* gameMode, const LoadedImage& image) {
    if (!gameMode || image.base == 0) {
        return;
    }
    std::lock_guard lock(g_hookMutex);
    auto** vtable = *reinterpret_cast<void***>(gameMode);
    if (!vtable) {
        return;
    }

    const auto buildTarget = reinterpret_cast<std::uintptr_t>(vtable[kBuildBlockSlot]);
    if (!inMinecraftText(buildTarget, image)) {
        if (g_logger) g_logger->warn("Fast Place: buildBlock vtable target was outside libminecraftpe.so.");
        return;
    }
    if (!g_buildBlockHook.installed()) {
        void* original = nullptr;
        pl::memory::HookHandle candidate(
            reinterpret_cast<void*>(buildTarget),
            reinterpret_cast<void*>(buildBlockDetour),
            &original,
            pl::memory::HookPriority::Normal);
        if (candidate.installed()) {
            g_originalBuildBlock = reinterpret_cast<BuildBlockFn>(original);
            g_buildBlockTarget = buildTarget;
            g_buildBlockHook = std::move(candidate);
            if (g_logger) g_logger->info("Fast Place: hooked SurvivalMode::buildBlock.");
        } else if (g_logger) {
            g_logger->error("Fast Place: could not hook buildBlock.");
        }
    }

    const auto continueTarget = reinterpret_cast<std::uintptr_t>(vtable[kContinueBuildSlot]);
    if (!inMinecraftText(continueTarget, image)) {
        if (g_logger) g_logger->warn("Fast Place: continueBuildBlock vtable target was outside libminecraftpe.so.");
        return;
    }
    if (!g_continueBuildHook.installed()) {
        void* original = nullptr;
        pl::memory::HookHandle candidate(
            reinterpret_cast<void*>(continueTarget),
            reinterpret_cast<void*>(continueBuildDetour),
            &original,
            pl::memory::HookPriority::Normal);
        if (candidate.installed()) {
            g_originalContinueBuild = reinterpret_cast<ContinueBuildFn>(original);
            g_continueBuildTarget = continueTarget;
            g_continueBuildHook = std::move(candidate);
            if (g_logger) g_logger->info("Fast Place: hooked SurvivalMode::continueBuildBlock.");
        } else if (g_logger) {
            g_logger->error("Fast Place: could not hook continueBuildBlock.");
        }
    }
}

bool installFastBreak() {
    LoadedImage image{};
    if (!validateImage(image)) {
        return false;
    }
    std::lock_guard lock(g_hookMutex);
    if (g_startDestroyHook.installed()) {
        return true;
    }

    void* original = nullptr;
    const auto target = image.base + kSurvivalStartDestroyRva;
    pl::memory::HookHandle candidate(
        reinterpret_cast<void*>(target),
        reinterpret_cast<void*>(startDestroyDetour),
        &original,
        pl::memory::HookPriority::Normal);
    if (!candidate.installed()) {
        if (g_logger) g_logger->error("Fast Break: could not hook SurvivalMode::startDestroyBlock.");
        return false;
    }

    g_originalStartDestroy = reinterpret_cast<StartDestroyFn>(original);
    g_startDestroyHook = std::move(candidate);
    if (g_logger) g_logger->info("Fast Break enabled for the inspected 1.26.70.03 ARM64 binary.");
    return true;
}

bool installFastPlace() {
    LoadedImage image{};
    if (!validateImage(image)) {
        return false;
    }
    std::lock_guard lock(g_hookMutex);
    if (g_startBuildHook.installed()) {
        return true;
    }

    void* original = nullptr;
    const auto target = image.base + kSurvivalStartBuildRva;
    pl::memory::HookHandle candidate(
        reinterpret_cast<void*>(target),
        reinterpret_cast<void*>(startBuildDetour),
        &original,
        pl::memory::HookPriority::Normal);
    if (!candidate.installed()) {
        if (g_logger) g_logger->error("Fast Place: could not hook SurvivalMode::startBuildBlock.");
        return false;
    }

    g_originalStartBuild = reinterpret_cast<StartBuildFn>(original);
    g_startBuildHook = std::move(candidate);
    if (g_logger) g_logger->info("Fast Place enabled for the inspected 1.26.70.03 ARM64 binary.");
    return true;
}

void resetHooks() {
    std::lock_guard lock(g_hookMutex);
    g_continueBuildHook.reset();
    g_buildBlockHook.reset();
    g_continueDestroyHook.reset();
    g_startBuildHook.reset();
    g_startDestroyHook.reset();

    g_originalContinueBuild = nullptr;
    g_originalBuildBlock = nullptr;
    g_originalContinueDestroy = nullptr;
    g_originalStartBuild = nullptr;
    g_originalStartDestroy = nullptr;

    g_continueDestroyTarget = 0;
    g_buildBlockTarget = 0;
    g_continueBuildTarget = 0;
}

void unregisterModules() {
    pl::modmenu::unregisterModule("fast_break");
    pl::modmenu::unregisterModule("fast_place");
}

bool registerModules() {
    const bool breakRegistered = pl::modmenu::ModuleBuilder("fast_break", "Fast Break")
        .modId("fast_break_place")
        .description("Enables the Fast Break hook for Survival mode.")
        .defaultEnabled(false)
        .onToggle([](std::string_view, bool enabled) {
            FastActionsMod::instance().toggleFastBreak(enabled);
        })
        .registerModule();

    const bool placeRegistered = pl::modmenu::ModuleBuilder("fast_place", "Fast Place")
        .modId("fast_break_place")
        .description("Enables the Fast Place hook for Survival mode.")
        .defaultEnabled(false)
        .onToggle([](std::string_view, bool enabled) {
            FastActionsMod::instance().toggleFastPlace(enabled);
        })
        .registerModule();

    if (!breakRegistered || !placeRegistered) {
        unregisterModules();
        return false;
    }
    return true;
}

} // namespace

FastActionsMod& FastActionsMod::instance() {
    static FastActionsMod mod;
    return mod;
}

bool FastActionsMod::load(pl::mod::ModContext& context) {
    g_logger = &context.logger();
    const auto configFile = context.modRootPath() / "config.json";
    const std::string hotkey = readConfiguredHotkey(configFile);
    const int keyCode = androidKeyCodeFor(hotkey);
    g_hotkeyCode.store(keyCode, std::memory_order_relaxed);

    if (keyCode == 0 && hotkey != "OFF" && hotkey != "NONE") {
        context.logger().warn("Unknown hotkey '{}'. Use A-Z, F1-F12, SPACE, ENTER, ESC, or OFF.", hotkey);
    } else if (keyCode != 0) {
        context.logger().info("Global toggle hotkey configured: {} (Android key code {}).", hotkey, keyCode);
    }
    return true;
}

bool FastActionsMod::enable(pl::mod::ModContext& context) {
    g_logger = &context.logger();
    g_modActive.store(true, std::memory_order_relaxed);
    registerHotkeyCallbackOnce();

    if (!registerModules()) {
        g_modActive.store(false, std::memory_order_relaxed);
        context.logger().error("Could not register Fast Break / Fast Place modules in LeviLauncher Mod Menu.");
        return false;
    }

    context.logger().info("Fast Break + Fast Place enabled. Open the in-game Mod Menu to switch either feature on.");
    return true;
}

bool FastActionsMod::disable(pl::mod::ModContext&) {
    g_modActive.store(false, std::memory_order_relaxed);
    g_hotkeyWasDown.store(false, std::memory_order_relaxed);
    g_fastBreakEnabled.store(false, std::memory_order_relaxed);
    g_fastPlaceEnabled.store(false, std::memory_order_relaxed);
    unregisterModules();
    resetHooks();
    return true;
}

bool FastActionsMod::unload(pl::mod::ModContext&) {
    g_modActive.store(false, std::memory_order_relaxed);
    g_hotkeyWasDown.store(false, std::memory_order_relaxed);
    g_fastBreakEnabled.store(false, std::memory_order_relaxed);
    g_fastPlaceEnabled.store(false, std::memory_order_relaxed);
    unregisterModules();
    resetHooks();
    g_logger = nullptr;
    return true;
}

void FastActionsMod::toggleFastBreak(bool enabled) {
    if (!enabled) {
        g_fastBreakEnabled.store(false, std::memory_order_relaxed);
        if (g_logger) g_logger->info("Fast Break disabled.");
        return;
    }
    const bool installed = installFastBreak();
    g_fastBreakEnabled.store(installed, std::memory_order_relaxed);
    if (!installed && g_logger) {
        g_logger->error("Fast Break was not enabled because the exact 1.26.70.03 binary check or hook installation failed.");
    }
}

void FastActionsMod::toggleFastPlace(bool enabled) {
    if (!enabled) {
        g_fastPlaceEnabled.store(false, std::memory_order_relaxed);
        if (g_logger) g_logger->info("Fast Place disabled.");
        return;
    }
    const bool installed = installFastPlace();
    g_fastPlaceEnabled.store(installed, std::memory_order_relaxed);
    if (!installed && g_logger) {
        g_logger->error("Fast Place was not enabled because the exact 1.26.70.03 binary check or hook installation failed.");
    }
}

} // namespace fast_break_place
