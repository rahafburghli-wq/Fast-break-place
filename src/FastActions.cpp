#include "FastActions.h"

#include <pl/ModMenu.hpp>
#include <pl/Input.hpp>
#include <pl/memory/Hook.hpp>

#include <link.h>
#include <elf.h>

#include <array>
#include <algorithm>
#include <string>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <cctype>
#include <fstream>
#include <filesystem>
#include <mutex>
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

// 1.26.70 ARM64 SurvivalMode/GameMode member layout derived from the
// corresponding LeviLamina GameMode.h declaration and 64-bit ABI alignment.
struct GameModeOffsetLayout {
    std::uintptr_t vtable;                         // 0x00
    std::uintptr_t player;                         // 0x08 (Player&)
    BlockPos destroyBlockPos;                      // 0x10
    std::uint8_t destroyBlockFace;                 // 0x1c
    std::byte padding0[3];                         // 0x1d
    float oldDestroyProgress;                      // 0x20
    float destroyProgress;                         // 0x24
    double lastDestroyTime;                        // 0x28
    float distanceTravelled;                       // 0x30
    Vec3 playerLastPosition;                       // 0x34
    std::byte buildContext[64];                    // 0x40
    float minPlayerSpeed;                          // 0x80
    std::int32_t continueBreakBlockCount;          // 0x84
    std::int64_t lastBuildTime;                    // 0x88
    std::int64_t noDestroyUntil;                   // 0x90
    std::int64_t noDestroySoundUntil;              // 0x98
    std::int64_t creativeDestructionTickDelayMs;   // 0xa0
    std::int64_t buildingTickDelayMs;              // 0xa8
    std::int64_t destroySoundDelayMs;              // 0xb0
    std::uintptr_t timer;                          // 0xb8
    std::uintptr_t messenger;                      // 0xc0
};
static_assert(offsetof(GameModeOffsetLayout, destroyBlockPos) == 0x10);
static_assert(offsetof(GameModeOffsetLayout, destroyBlockFace) == 0x1c);
static_assert(offsetof(GameModeOffsetLayout, oldDestroyProgress) == 0x20);
static_assert(offsetof(GameModeOffsetLayout, destroyProgress) == 0x24);
static_assert(offsetof(GameModeOffsetLayout, lastDestroyTime) == 0x28);
static_assert(offsetof(GameModeOffsetLayout, lastBuildTime) == 0x88);
static_assert(offsetof(GameModeOffsetLayout, creativeDestructionTickDelayMs) == 0xa0);
static_assert(offsetof(GameModeOffsetLayout, buildingTickDelayMs) == 0xa8);
static_assert(sizeof(GameModeOffsetLayout) == 0xc8);

constexpr std::size_t kDestroyBlockPosOffset = offsetof(GameModeOffsetLayout, destroyBlockPos);
constexpr std::size_t kDestroyBlockFaceOffset = offsetof(GameModeOffsetLayout, destroyBlockFace);
constexpr std::size_t kOldDestroyProgressOffset = offsetof(GameModeOffsetLayout, oldDestroyProgress);
constexpr std::size_t kDestroyProgressOffset = offsetof(GameModeOffsetLayout, destroyProgress);
constexpr std::size_t kLastDestroyTimeOffset = offsetof(GameModeOffsetLayout, lastDestroyTime);
constexpr std::size_t kLastBuildTimeOffset = offsetof(GameModeOffsetLayout, lastBuildTime);
constexpr std::size_t kNoDestroyUntilOffset = offsetof(GameModeOffsetLayout, noDestroyUntil);
constexpr std::size_t kCreativeDestructionTickDelayOffset =
    offsetof(GameModeOffsetLayout, creativeDestructionTickDelayMs);
constexpr std::size_t kBuildingTickDelayOffset =
    offsetof(GameModeOffsetLayout, buildingTickDelayMs);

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
std::atomic_bool g_loggedFastBreakUse{false};
std::atomic_bool g_loggedFastPlaceUse{false};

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

std::atomic<int> g_hotkeyKeyCode{136}; // Android KEYCODE_F6.
std::atomic_bool g_hotkeyDown{false};
std::atomic_bool g_lifecycleActive{false};
std::atomic_bool g_inputCallbackRegistered{false};

std::string readHotkeySetting(const std::filesystem::path& configPath) {
    std::ifstream stream(configPath, std::ios::binary);
    if (!stream) {
        return "F6";
    }

    std::string contents;
    std::getline(stream, contents, '\0');
    const auto keyPos = contents.find("\"hotkey\"");
    if (keyPos == std::string::npos) {
        return "F6";
    }
    const auto colon = contents.find(':', keyPos);
    if (colon == std::string::npos) {
        return "F6";
    }
    const auto firstQuote = contents.find('"', colon + 1);
    if (firstQuote == std::string::npos) {
        return "F6";
    }
    const auto lastQuote = contents.find('"', firstQuote + 1);
    if (lastQuote == std::string::npos) {
        return "F6";
    }
    return contents.substr(firstQuote + 1, lastQuote - firstQuote - 1);
}

int androidKeyCodeFromName(std::string name) {
    while (!name.empty() && std::isspace(static_cast<unsigned char>(name.front()))) {
        name.erase(name.begin());
    }
    while (!name.empty() && std::isspace(static_cast<unsigned char>(name.back()))) {
        name.pop_back();
    }
    std::transform(name.begin(), name.end(), name.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });

    if (name.empty() || name == "NONE" || name == "OFF") {
        return 0;
    }
    if (name.size() == 1) {
        const char ch = name.front();
        if (ch >= 'A' && ch <= 'Z') return 29 + (ch - 'A'); // Android KEYCODE_A..Z.
        if (ch >= '0' && ch <= '9') return 7 + (ch - '0');  // Android KEYCODE_0..9.
    }
    if (name.size() >= 2 && name.front() == 'F') {
        try {
            const int functionKey = std::stoi(name.substr(1));
            if (functionKey >= 1 && functionKey <= 12) return 130 + functionKey;
        } catch (...) {
            return 0;
        }
    }
    if (name == "SPACE") return 62;
    if (name == "TAB") return 61;
    if (name == "ENTER") return 66;
    if (name == "ESC" || name == "ESCAPE") return 111;
    if (name == "BACKSPACE") return 67;
    return 0;
}

void registerHotkeyCallback() {
    bool expected = false;
    if (!g_inputCallbackRegistered.compare_exchange_strong(expected, true)) {
        return;
    }

    pl::input::registerKeyCallback([](const pl::input::KeyEvent& event) {
        if (!g_lifecycleActive.load(std::memory_order_relaxed)) {
            g_hotkeyDown.store(false, std::memory_order_relaxed);
            return false;
        }

        const int configuredKey = g_hotkeyKeyCode.load(std::memory_order_relaxed);
        if (configuredKey == 0 || event.keyCode != configuredKey) {
            return false;
        }

        if (!event.isKeyDown) {
            g_hotkeyDown.store(false, std::memory_order_relaxed);
            return true;
        }
        if (g_hotkeyDown.exchange(true, std::memory_order_relaxed)) {
            return true; // Ignore Android key-repeat events.
        }

        const bool anyEnabled =
            g_fastBreakEnabled.load(std::memory_order_relaxed) ||
            g_fastPlaceEnabled.load(std::memory_order_relaxed);
        const bool enable = !anyEnabled;
        pl::modmenu::setModuleEnabled("fast_break", enable);
        pl::modmenu::setModuleEnabled("fast_place", enable);
        return true;
    });
}


struct LoadedImage {
    std::uintptr_t base{};
    std::uintptr_t executableBegin{};
    std::uintptr_t executableEnd{};
    bool buildIdFound{};
    std::array<std::uint8_t, 20> buildId{};
};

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
    const std::uint64_t zeroTimePoint = 0;
    std::memcpy(static_cast<std::byte*>(gameMode) + kNoDestroyUntilOffset,
                &zeroTimePoint, sizeof(zeroTimePoint));
}

// GameMode stores mining time as a double, separate from its post-break cooldown.
// Resetting only mNoDestroyUntil removes the cooldown but does not advance mining.
void clearFastBreakTimers(void* gameMode) {
    if (!gameMode) {
        return;
    }
    auto* bytes = static_cast<std::byte*>(gameMode);
    const double zeroDestroyTime = 0.0;
    const std::int64_t zeroDelayMilliseconds = 0;

    std::memcpy(bytes + kLastDestroyTimeOffset, &zeroDestroyTime,
                sizeof(zeroDestroyTime));
    clearNoDestroyUntil(gameMode);

    // Mojang's Bedrock documentation identifies this as the 250 ms Survival
    // delay between destroyed blocks. It is separate from mining progress.
    std::memcpy(bytes + kCreativeDestructionTickDelayOffset,
                &zeroDelayMilliseconds, sizeof(zeroDelayMilliseconds));
}

// The build delay is stored independently from the last-build timestamp.
void clearFastPlaceTimers(void* gameMode) {
    if (!gameMode) {
        return;
    }
    const std::uint64_t zeroTimePoint = 0;
    const std::int64_t zeroDelayMilliseconds = 0;
    auto* bytes = static_cast<std::byte*>(gameMode);
    std::memcpy(bytes + kLastBuildTimeOffset, &zeroTimePoint, sizeof(zeroTimePoint));
    std::memcpy(bytes + kBuildingTickDelayOffset, &zeroDelayMilliseconds,
                sizeof(zeroDelayMilliseconds));
}

void armContinueDestroy(void* gameMode, const LoadedImage& image);
void armBuildHooks(void* gameMode, const LoadedImage& image);

bool startDestroyDetour(void* gameMode, const BlockPos& pos,
                        std::uint8_t face, bool& hasDestroyedBlock) {
    LoadedImage image{};
    const bool active = g_fastBreakEnabled.load(std::memory_order_relaxed);
    if (active) {
        dl_iterate_phdr(findMinecraftImage, &image);
        armContinueDestroy(gameMode, image);
        clearFastBreakTimers(gameMode);
        if (g_logger && !g_loggedFastBreakUse.exchange(true, std::memory_order_relaxed)) {
            g_logger->info("Fast Break: mining-time bypass is active.");
        }
    }

    const bool result = g_originalStartDestroy
        ? g_originalStartDestroy(gameMode, pos, face, hasDestroyedBlock)
        : false;

    if (active) {
        clearFastBreakTimers(gameMode);
    }
    return result;
}

bool continueDestroyDetour(void* gameMode, const BlockPos& pos,
                           std::uint8_t face, const Vec3& playerPos,
                           bool& hasDestroyedBlock) {
    const bool active = g_fastBreakEnabled.load(std::memory_order_relaxed);
    if (active && gameMode) {
        auto* bytes = static_cast<std::byte*>(gameMode);

        // Keep the native GameMode target aligned with this continuation and
        // set its actual progress accumulator to the completion threshold.
        // The native destroy routine still performs block/tool/item handling.
        constexpr float completedProgress = 1.0f;
        std::memcpy(bytes + kDestroyBlockPosOffset, &pos, sizeof(pos));
        std::memcpy(bytes + kDestroyBlockFaceOffset, &face, sizeof(face));
        std::memcpy(bytes + kOldDestroyProgressOffset, &completedProgress,
                    sizeof(completedProgress));
        std::memcpy(bytes + kDestroyProgressOffset, &completedProgress,
                    sizeof(completedProgress));
        clearFastBreakTimers(gameMode);
    }

    const bool result = g_originalContinueDestroy
        ? g_originalContinueDestroy(gameMode, pos, face, playerPos, hasDestroyedBlock)
        : false;

    if (active) {
        clearFastBreakTimers(gameMode);
    }
    return result;
}

void startBuildDetour(void* gameMode, const BlockPos& pos,
                      std::uint8_t face, std::uint8_t handSlot) {
    if (g_fastPlaceEnabled.load(std::memory_order_relaxed)) {
        LoadedImage image{};
        dl_iterate_phdr(findMinecraftImage, &image);
        armBuildHooks(gameMode, image);
        clearFastPlaceTimers(gameMode);
        if (g_logger && !g_loggedFastPlaceUse.exchange(true, std::memory_order_relaxed)) {
            g_logger->info("Fast Place: build-delay bypass is active.");
        }
    }

    if (g_originalStartBuild) {
        g_originalStartBuild(gameMode, pos, face, handSlot);
    }
}

bool buildBlockDetour(void* gameMode, const BlockPos& pos,
                      std::uint8_t face, std::uint8_t handSlot,
                      bool isSimTick) {
    if (g_fastPlaceEnabled.load(std::memory_order_relaxed)) {
        clearFastPlaceTimers(gameMode);
    }

    return g_originalBuildBlock
        ? g_originalBuildBlock(gameMode, pos, face, handSlot, isSimTick)
        : false;
}

void continueBuildDetour(void* gameMode, const BlockPos& pos,
                         std::uint8_t face, std::uint8_t handSlot,
                         float buildDelayScale) {
    const bool active = g_fastPlaceEnabled.load(std::memory_order_relaxed);
    if (active) {
        clearFastPlaceTimers(gameMode);
        // continueBuildBlock forwards this scale into the native placement-delay
        // calculation. Zero removes that local delay instead of merely clearing
        // the timestamp after the decision has already been made.
        buildDelayScale = 0.0f;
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

} // namespace

FastActionsMod& FastActionsMod::instance() {
    static FastActionsMod mod;
    return mod;
}

bool FastActionsMod::load(pl::mod::ModContext& context) {
    g_logger = &context.logger();
    const auto hotkeyName = readHotkeySetting(context.configDir() / "config.json");
    const int hotkeyCode = androidKeyCodeFromName(hotkeyName);
    g_hotkeyKeyCode.store(hotkeyCode, std::memory_order_relaxed);
    registerHotkeyCallback();

    if (hotkeyCode == 0 && !hotkeyName.empty() &&
        hotkeyName != "NONE" && hotkeyName != "OFF") {
        context.logger().warn("Fast Break/Place: unsupported hotkey '{}'; hotkey toggling is disabled.", hotkeyName);
    } else {
        context.logger().info("Fast Break/Place: hotkey '{}' loaded.", hotkeyName);
    }
    return true;
}

bool FastActionsMod::enable(pl::mod::ModContext& context) {
    g_lifecycleActive.store(true, std::memory_order_relaxed);
    g_hotkeyDown.store(false, std::memory_order_relaxed);

    const bool breakRegistered = pl::modmenu::ModuleBuilder("fast_break", "Fast Break")
        .modId(context.id())
        .description("Attempts immediate local Survival block breaking and removes the local post-break delay. Server-authoritative worlds may reject faster client predictions.")
        .defaultEnabled(false)
        .onToggle([](std::string_view, bool enabled) {
            FastActionsMod::instance().toggleFastBreak(enabled);
        })
        .registerModule();

    const bool placeRegistered = pl::modmenu::ModuleBuilder("fast_place", "Fast Place")
        .modId(context.id())
        .description("Removes the local progressive block-placement delay. Multiplayer servers may still rate-limit accepted placements.")
        .defaultEnabled(false)
        .onToggle([](std::string_view, bool enabled) {
            FastActionsMod::instance().toggleFastPlace(enabled);
        })
        .registerModule();

    if (!breakRegistered || !placeRegistered) {
        context.logger().error("Could not register Fast Break / Fast Place modules (break={}, place={}).",
                               breakRegistered, placeRegistered);
        pl::modmenu::unregisterModule("fast_break");
        pl::modmenu::unregisterModule("fast_place");
        g_lifecycleActive.store(false, std::memory_order_relaxed);
        return false;
    }

    context.logger().info("Fast Break + Fast Place enabled. Both modules are available in the in-game Mod Menu.");
    return true;
}

bool FastActionsMod::disable(pl::mod::ModContext&) {
    g_lifecycleActive.store(false, std::memory_order_relaxed);
    g_hotkeyDown.store(false, std::memory_order_relaxed);
    g_fastBreakEnabled.store(false, std::memory_order_relaxed);
    g_fastPlaceEnabled.store(false, std::memory_order_relaxed);
    pl::modmenu::unregisterModule("fast_break");
    pl::modmenu::unregisterModule("fast_place");
    return true;
}

bool FastActionsMod::unload(pl::mod::ModContext&) {
    g_lifecycleActive.store(false, std::memory_order_relaxed);
    g_hotkeyDown.store(false, std::memory_order_relaxed);
    g_fastBreakEnabled.store(false, std::memory_order_relaxed);
    g_fastPlaceEnabled.store(false, std::memory_order_relaxed);
    pl::modmenu::unregisterModule("fast_break");
    pl::modmenu::unregisterModule("fast_place");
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
    if (!installed) {
        pl::modmenu::setModuleEnabled("fast_break", false);
        if (g_logger) g_logger->error("Fast Break could not enable: the 1.26.70.03 binary check or hook installation failed.");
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
    if (!installed) {
        pl::modmenu::setModuleEnabled("fast_place", false);
        if (g_logger) g_logger->error("Fast Place could not enable: the 1.26.70.03 binary check or hook installation failed.");
    }
}

} // namespace fast_break_place
