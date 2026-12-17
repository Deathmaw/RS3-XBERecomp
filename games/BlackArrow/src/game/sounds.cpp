// Black Arrow's copy of Rainbow Six 3's sounds.cpp (its addresses by tools\port_addr.ps1, 2026-12-14: 0x78C10 -> 0x37600,
// 0x86CB0 -> 0x39AF0, the stream source vtable 0x492D58 -> 0x50E2A8, checked by its entries). Notes, Rainbow Six 3's
// addresses:
// The overlay's Audio volumes (game_info SoundCategory) for Rainbow Six 3's sound engine, which plays from memory of
// its own, not where a bank file was read to (measured 2026-12-14: every buffer's data "no file read there"). 0x78C10
// starts a sample: its first argument is the sample's record, whose first word is its id, the bank's in the high half
// (0x00C2xxxx SFX_Menus, 0x0065xxxx Assault_AK47, 0x0254xxxx X_Voices_Clark_Briefs), and each bank file (.SB2)
// names its id at 0x1C. So the bank ids are read from the disc's Sounds folder once, each sorted by its file's name,
// and while 0x78C10 runs the SDK is told the category: the buffer it gives data or plays takes it (audio::SetStarting)
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <unordered_map>

#include "app/app.h"
#include "audio/audio.h"
#include "core/log.h"
#include "kernel/disc.h"
#include "kernel/kernel.h"
#include "xdk/hle.h"

namespace {

std::unordered_map<uint32_t, int> g_banks;  // bank id: category
std::once_flag g_read;

void Add(const std::string& xbox_path, const uint8_t* head) {
    uint32_t id = (uint32_t(head[0x1C]) | uint32_t(head[0x1D]) << 8 | uint32_t(head[0x1E]) << 16 |
                   uint32_t(head[0x1F]) << 24) >> 16;
    int category = app::kGame.sound_category ? app::kGame.sound_category(xbox_path.c_str()) : audio::kSoundOther;
    if (category > audio::kSoundOther) g_banks.emplace(id, category);
}

bool IsBank(const std::string& name) {
    return name.size() > 4 && _stricmp(name.c_str() + name.size() - 4, ".sb2") == 0;
}

// each .SB2 in Sounds and its language folders: from the disc image, else the extracted folder
void ReadBanks() {
    uint8_t head[0x20];
    if (const kernel::Disc* disc = kernel::MountedDisc()) {
        if (const kernel::Disc::Entry* sounds = disc->Find("Sounds")) {
            auto scan = [&](const kernel::Disc::Entry& dir, const std::string& at) {
                for (const auto& e : dir.children)
                    if (!e.dir && IsBank(e.name) && disc->Read(e, 0, head, sizeof head) == sizeof head)
                        Add(at + e.name, head);
            };
            scan(*sounds, "D:\\Sounds\\");
            for (const auto& e : sounds->children)
                if (e.dir) scan(e, "D:\\Sounds\\" + e.name + "\\");
        }
    } else {
        std::string host = kernel::ResolvePath("D:\\Sounds", 0);
        std::error_code ec;
        if (!host.empty())
            for (auto it = std::filesystem::recursive_directory_iterator(host, ec);
                 it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
                if (ec) break;
                std::string name = it->path().filename().string();
                if (!it->is_regular_file(ec) || !IsBank(name)) continue;
                std::ifstream f(it->path(), std::ios::binary);
                if (f.read(reinterpret_cast<char*>(head), sizeof head))
                    Add("D:\\Sounds\\" + std::filesystem::relative(it->path(), host, ec).string(), head);
            }
    }
    LOGR("sounds: %zu banks sorted for the volumes", g_banks.size());
}

}  // namespace

X86_EXTERN_FUNC(__imp__sub_00037600);
X86_FUNC(sub_00037600) {
    std::call_once(g_read, ReadBanks);
    uint32_t rec = X86_MEM32(ctx.esp + 4);
    int category = audio::kSoundOther;
    if (rec) {
        auto it = g_banks.find(X86_MEM32(rec) >> 16);
        if (it != g_banks.end()) category = it->second;
    }
    audio::SetStarting(category);
    __imp__sub_00037600(ctx, base);
    audio::SetStarting(audio::kSoundOther);
}


// Dare's software sounds: its streams (each level's background ambience, the menus' music) are decoded and mixed by
// Dare itself into one 48 kHz stereo buffer (made in 0x78720, played through 0x82940), so no DirectSound voice is
// theirs. Its mixer 0x86E50 decodes each sound with 0x86CB0 (eax = the sound; arguments: the mixer, the request
// {frames, destination}, the frames decoded): the first straight into the mix, the rest into a work buffer added in
// after (0x865F0). So each sound is scaled by its volume as it is decoded. Its resource id (bank id in the high half,
// as the samples') is at [[[sound] + 0x34] + 4] for a stream source (vtable 0x50E2A8), found by searching the menu
// music's objects for the id in Dare's table of playing streams (0x4DE318), 2026-12-14
int StreamCategory(uint8_t* base, uint32_t sound) {
    uint32_t source = X86_MEM32(sound);
    if (source < 0x10000 || X86_MEM32(source) != 0x50E2A8) return audio::kSoundOther;
    uint32_t reader = X86_MEM32(source + 0x34);
    if (reader < 0x10000) return audio::kSoundOther;
    uint32_t record = X86_MEM32(reader + 4);
    if (record < 0x10000) return audio::kSoundOther;
    auto it = g_banks.find(X86_MEM32(record) >> 16);
    return it == g_banks.end() ? audio::kSoundOther : it->second;
}

X86_EXTERN_FUNC(__imp__sub_00039AF0);
X86_FUNC(sub_00039AF0) {
    std::call_once(g_read, ReadBanks);
    uint32_t sound = ctx.eax, mixer = X86_MEM32(ctx.esp + 4), request = X86_MEM32(ctx.esp + 8),
             decoded = X86_MEM32(ctx.esp + 12);
    __imp__sub_00039AF0(ctx, base);
    int category = sound ? StreamCategory(base, sound) : audio::kSoundOther;
    static std::unordered_map<uint32_t, int> told;  // each stream once in the log: how it was sorted
    if (category && told.size() < 200 && told.emplace(sound, category).second)
        LOGR("sounds: Dare stream %08X: %s", X86_MEM32(X86_MEM32(X86_MEM32(X86_MEM32(sound) + 0x34) + 4)),
             audio::SoundCategoryName(category));
    float level = audio::SoundLevel(category);
    if (level >= 0.999f || !request || !decoded) return;
    // the frames decoded, never more than asked for (the request's first word), each [mixer + 0x2C] bytes
    uint32_t frames = std::min(X86_MEM32(decoded), X86_MEM32(request));
    uint32_t bytes = frames * X86_MEM32(mixer + 0x2C), at = X86_MEM32(request + 4);
    if (!at || bytes > 0x100000) return;
    int16_t* s = reinterpret_cast<int16_t*>(base + at);
    for (uint32_t i = 0; i < bytes / 2; i++) s[i] = int16_t(s[i] * level);
}
