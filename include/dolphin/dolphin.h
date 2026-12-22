#pragma once
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <iterator>
#include <string_view>
#include <vector>
#include <Hooking.Patterns.h>
#include <utility/Scan.hpp>
#include "ppc.hpp"
#include "module/module.h"
#include "module/LoaderCode.h"

// Access to a GameCube game running in Dolphin from inside its process. No function of Dolphin.exe is called: the
// game itself makes patched code visible to the emulator, and the speed limit is a flag that is written directly.
class Dolphin
{
public:
    static inline uintptr_t GameMemoryStart = 0;
    static inline uintptr_t GameMemoryEnd = 0;
    static inline uintptr_t ImageBase = 0;

private:
    // A small routine in the game's memory, in exception vectors the console's processor doesn't have, runs as the
    // game's frame interrupt handler: it invalidates the instruction cache at the queued addresses, which makes the
    // emulator translate new code, and continues in the next handler, the loader (module/loader.cpp). Save states can
    // contain the routine, so it stays as it is.
    static constexpr uint32_t GuestQueue = 0x80001500;             // the next handler, the count, the addresses
    static constexpr uint32_t GuestQueueSize = 64;
    static constexpr uint32_t GuestCode = GuestQueue + 8 + GuestQueueSize * 4;
    static constexpr uint32_t FrameInterruptHandler = 0x80003040 + 24 * 4;  // OS interrupt table, video retrace
    static constexpr uint32_t DiscMagicAddress = 0x8000001C;
    static constexpr uint32_t DiscMagic = 0xC2339F3D;
    // The memory a heap keeps free at least, so that the game's own small allocations still find a place
    static constexpr uint32_t HeapReserve = 0x10000;
    static constexpr uint32_t GuestRoutine[] =
    {
        0x3CA08000,     // lis    r5, 0x8000
        0x60A51500,     // ori    r5, r5, 0x1500
        0x80C50004,     // lwz    r6, 4(r5)
        0x2C060000,     // cmpwi  r6, 0
        0x4182002C,     // beq    done
        0x7CC903A6,     // mtctr  r6
        0x38E50004,     // addi   r7, r5, 4
        0x85070004,     // lwzu   r8, 4(r7)         next:
        0x7C0040AC,     // dcbf   0, r8
        0x7C0047AC,     // icbi   0, r8
        0x4200FFF4,     // bdnz   next
        0x7C0004AC,     // sync
        0x4C00012C,     // isync
        0x38000000,     // li     r0, 0
        0x90050004,     // stw    r0, 4(r5)
        0x81850000,     // lwz    r12, 0(r5)        done:
        0x7D8903A6,     // mtctr  r12
        0x4E800420,     // bctr
    };

    static inline const ModuleImage* Image = nullptr;
    static inline ULONGLONG NextRequest = 0;

    static LoaderData& Loader()
    {
        return *Pointer<LoaderData>(GAMECUBE_LOADER_DATA);
    }

    static uint32_t ReadWord(uint32_t address)
    {
        return powerpc::swap32(*Pointer<volatile uint32_t>(address));
    }

    static void WriteWord(uint32_t address, uint32_t value)
    {
        std::atomic_ref<uint32_t>(*Pointer<uint32_t>(address)).store(powerpc::swap32(value), std::memory_order_release);
    }

    static bool IsGameAddress(uint32_t address)
    {
        return address >= ImageBase && address < ImageBase + (GameMemoryEnd - GameMemoryStart);
    }

    // The function that shows "Fog: {}" for its hotkey also applies the speed limit hotkey, through a function that
    // only stores its argument in a flag. The flag counts as found when exactly one such function is called there and
    // a second function that only returns the same flag exists.
    static volatile bool* FindSpeedLimitFlag()
    {
        const auto module = GetModuleHandleW(nullptr);
        const auto base = reinterpret_cast<uintptr_t>(module);
        const auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
        uintptr_t textStart = 0, textEnd = 0;
        auto section = IMAGE_FIRST_SECTION(nt);
        for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i)
        {
            if (std::memcmp(section[i].Name, ".text", 6) == 0)
            {
                textStart = base + section[i].VirtualAddress;
                textEnd = textStart + section[i].Misc.VirtualSize;
            }
        }
        auto isWritableData = [&](uintptr_t address)
        {
            for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i)
            {
                const auto start = base + section[i].VirtualAddress;
                if (address >= start && address < start + section[i].Misc.VirtualSize)
                    return (section[i].Characteristics & IMAGE_SCN_MEM_WRITE) != 0;
            }
            return false;
        };
        auto relative = [](uintptr_t at)
        {
            int32_t offset;
            std::memcpy(&offset, reinterpret_cast<const void*>(at), sizeof(offset));
            return at + 4 + offset;
        };
        auto matches = [](uintptr_t at, std::initializer_list<uint8_t> bytes)
        {
            return std::equal(bytes.begin(), bytes.end(), reinterpret_cast<const uint8_t*>(at));
        };

        const auto text = utility::scan_string(module, "Fog: {}");
        if (!textStart || !text)
            return nullptr;

        uintptr_t flag = 0;
        for (const auto reference : utility::scan_displacement_references(module, *text))
        {
            DWORD64 imageBase = 0;
            const auto function = RtlLookupFunctionEntry(reference, &imageBase, nullptr);
            if (!function)
                continue;
            for (auto at = imageBase + function->BeginAddress; at + 5 <= imageBase + function->EndAddress; ++at)
            {
                if (!matches(at, { 0xE8 }))
                    continue;
                const auto target = relative(at + 1);
                // mov [flag], cl / ret
                if (target < textStart || target + 7 > textEnd || !matches(target, { 0x88, 0x0D }) || !matches(target + 6, { 0xC3 }))
                    continue;
                const auto stored = relative(target + 2);
                if (!isWritableData(stored) || (flag && flag != stored))
                    return nullptr;
                flag = stored;
            }
        }
        if (!flag)
            return nullptr;

        for (auto at = textStart; at + 8 <= textEnd; ++at)
        {
            // mov al, [flag] / ret, or movzx eax, [flag] / ret
            if ((matches(at, { 0x8A, 0x05 }) && matches(at + 6, { 0xC3 }) && relative(at + 2) == flag) ||
                (matches(at, { 0x0F, 0xB6, 0x05 }) && matches(at + 7, { 0xC3 }) && relative(at + 3) == flag))
                return reinterpret_cast<volatile bool*>(flag);
        }
        return nullptr;
    }

    // The emulated memory of a running GameCube game: a mapped view that starts with the header of its disc
    static bool IsGameMemory(const MEMORY_BASIC_INFORMATION& info)
    {
        return info.State == MEM_COMMIT && info.Type == MEM_MAPPED && info.Protect == PAGE_READWRITE && info.RegionSize >= 0x2000000 &&
            powerpc::swap32(*reinterpret_cast<const uint32_t*>(uintptr_t(info.BaseAddress) + (DiscMagicAddress - 0x80000000))) == DiscMagic;
    }

    static void FindEmulatorMemory()
    {
        uintptr_t address = 0;
        MEMORY_BASIC_INFORMATION info;
        while (VirtualQuery(reinterpret_cast<LPCVOID>(address), &info, sizeof(info)))
        {
            if (IsGameMemory(info))
            {
                GameMemoryEnd = uintptr_t(info.BaseAddress) + 0x01800000;
                ImageBase = 0x80000000;
                GameMemoryStart = uintptr_t(info.BaseAddress);
                return;
            }
            address = uintptr_t(info.BaseAddress) + info.RegionSize;
        }
    }

public:
    template <typename T>
    static T* Pointer(uint32_t address)
    {
        return reinterpret_cast<T*>(GameMemoryStart + (address - ImageBase));
    }

    // Lets the emulation run without its speed limit until it is called with false. Dolphin sets the flag from its
    // hotkey several times a second, so it has to be repeated meanwhile. Does nothing when the flag isn't found.
    static void SetSpeedLimitDisabled(bool disabled)
    {
        static const auto flag = FindSpeedLimitFlag();
        if (flag)
            *flag = disabled;
    }

    // One of the heaps of the console's operating system, which all games' programs contain
    struct Heap
    {
        uint32_t size = 0;          // 0: not in use
        uint32_t largestBlock = 0;
        uint32_t cells = 0;         // the first allocated block
    };

    // The heaps of the running game, empty until it has set them up. They are read while the game changes them, so a
    // number can be wrong once.
    static std::vector<Heap> Heaps()
    {
        std::vector<Heap> heaps;
        // lis r13 / ori r13 / blr: the base register of the program's variables
        auto base = Find("3D A0 ? ? 61 AD ? ? 4E 80 00 20");
        const auto allocate = FindAllocator();
        if (base.empty() || !allocate)
            return heaps;
        const auto address = Address(base.get_first<void>(0));
        const auto variables = ReadWord(address) << 16 | (ReadWord(address + 4) & 0xFFFF);
        const auto array = variables + int16_t(ReadWord(allocate + 4));
        if (!IsGameAddress(array) || !IsGameAddress(ReadWord(array)))
            return heaps;
        const auto count = ReadWord(array + 4);
        for (uint32_t i = 0; i < count && i < 32; ++i)
        {
            const auto entry = ReadWord(array) + i * 12;
            auto& heap = heaps.emplace_back();
            if (!IsGameAddress(entry) || int32_t(ReadWord(entry)) < 0)
                continue;
            heap.size = ReadWord(entry);
            heap.cells = ReadWord(entry + 8);
            ForEachCell(ReadWord(entry + 4), [&](uint32_t cell)
            {
                heap.largestBlock = (std::max)(heap.largestBlock, ReadWord(cell + 8));
                return true;
            });
        }
        return heaps;
    }

    // The module this plugin puts into the game
    static void SetModule(const ModuleImage& image)
    {
        Image = &image;
    }

    enum class ModuleState
    {
        NotReady,
        Loaded,         // in the game's memory: its data can be written, StartModule runs it
        Running,
    };

    // Brings the module into the game, called again and again: everything it knows is read from the game's memory, which
    // a loaded state or a reset can change at any time.
    static ModuleState UpdateModule()
    {
        if (!InstallLoader())
            return ModuleState::NotReady;

        auto& loader = Loader();
        if (loader.request != ModuleRequestNone)
            return ModuleState::NotReady;
        switch (loader.status)
        {
        case ModuleStatusRunning:
        {
            const auto header = Pointer<ModuleHeader>(loader.block);
            if (header->magic == GAMECUBE_MODULE_MAGIC && header->hash == Image->hash)
                return ModuleState::Running;
            loader.request = ModuleRequestRemove;       // of another version, from a loaded state
            return ModuleState::NotReady;
        }
        case ModuleStatusAllocated:
            // A state can have a block for another module. It stays unused then, as the game's memory manager can only
            // be called in the game.
            if (loader.size != Image->size)
            {
                loader.status = ModuleStatusNone;
                return ModuleState::NotReady;
            }
            WriteModule(loader.block);
            return ModuleState::Loaded;
        default:
            // The memory is searched for the heaps, so not in every pass
            if (GetTickCount64() >= NextRequest)
            {
                NextRequest = GetTickCount64() + 10;
                RequestMemory();
            }
            return ModuleState::NotReady;
        }
    }

    static void StartModule()
    {
        Loader().request = ModuleRequestStart;
    }

    // False after a reset: what the module wrote last is still in the memory then, but it is not called any more
    static bool ModuleRunning()
    {
        return ReadWord(FrameInterruptHandler) == GuestCode && Loader().status == ModuleStatusRunning;
    }

    // The structure Data of the module, only while it is loaded or runs
    template <typename T>
    static T& ModuleData()
    {
        return *Pointer<T>(Loader().block + Image->data);
    }

    // Whether the instruction at the address goes to the module: false once the game has loaded its code again
    static bool IsHooked(uint32_t address)
    {
        if (!IsGameAddress(address) || address % 4 != 0)
            return false;
        const auto instruction = ReadWord(address);
        if (instruction >> 26 != 18)
            return false;
        const auto target = address + (int32_t(instruction << 6) >> 6 & ~3);
        return target - Loader().block < Loader().size;
    }

    static uint32_t Address(const void* p)
    {
        return uint32_t(uintptr_t(p) - GameMemoryStart + ImageBase);
    }

private:
    // The main program is loaded at the start of the memory
    static hook::pattern Find(std::string_view bytes)
    {
        return hook::pattern(GameMemoryStart, GameMemoryStart + 0x400000, bytes);
    }

    // OSAllocFromHeap, 0 when the program doesn't have it
    static uint32_t FindAllocator()
    {
        auto allocate = Find("1C 03 00 0C 80 6D ? ? 7C A3 02 14 38 04 00 3F 80 C5 00 04 54 03 00 34");
        return allocate.empty() ? 0 : Address(allocate.get_first<void>(0));
    }

    template <typename Function>
    static void ForEachCell(uint32_t cell, Function function)
    {
        for (int i = 0; i < 65536 && IsGameAddress(cell) && cell % 4 == 0; ++i)
        {
            if (!function(cell))
                return;
            cell = ReadWord(cell + 4);
        }
    }

    // Whether the module's block still belongs to it. The game changes the list meanwhile, so it is read again when the
    // block is missing.
    static bool BlockAllocated()
    {
        for (int i = 0; i < 5; ++i)
        {
            const auto heaps = Heaps();
            if (Loader().heap >= heaps.size())
                return false;
            bool found = false;
            ForEachCell(heaps[Loader().heap].cells, [&](uint32_t cell)
            {
                found = cell + 0x20 == Loader().block;
                return !found;
            });
            if (found)
                return true;
        }
        return false;
    }

    // Keeps the loader in the game's memory. The game brings its own handler back when it sets up its video output again,
    // after a reset and with a loaded state. True while the loader is called.
    static bool InstallLoader()
    {
        const auto handler = ReadWord(FrameInterruptHandler);
        if (!IsGameAddress(handler))
            return false;       // the game hasn't set up its video output yet

        auto& loader = Loader();
        const bool current = loader.magic == GAMECUBE_LOADER_MAGIC && std::equal(std::begin(LoaderCode), std::end(LoaderCode), Pointer<uint32_t>(GAMECUBE_LOADER_CODE),
            [](uint32_t code, uint32_t inMemory) { return code == powerpc::swap32(inMemory); });
        if (handler == GuestCode && current)
            return true;

        // The first word there has always been the game's handler
        const bool ownHandler = handler >= GAMECUBE_LOADER_DATA && handler < GuestCode + sizeof(GuestRoutine);
        const auto gameHandler = ownHandler ? ReadWord(GAMECUBE_LOADER_DATA) : handler;
        if (!current || !BlockAllocated())
        {
            for (uint32_t i = 0; i < sizeof(LoaderData); i += 4)
                WriteWord(GAMECUBE_LOADER_DATA + i, 0);
        }
        loader.FrameInterruptHandler = gameHandler;
        WriteWord(GuestQueue, gameHandler);
        for (uint32_t i = 0; i < std::size(LoaderCode); ++i)
            WriteWord(GAMECUBE_LOADER_CODE + i * 4, LoaderCode[i]);
        loader.magic = GAMECUBE_LOADER_MAGIC;
        uint32_t count = 0;
        for (auto line = GAMECUBE_LOADER_CODE; line < GAMECUBE_LOADER_CODE + sizeof(LoaderCode); line += 32)
            WriteWord(GuestQueue + 8 + count++ * 4, line);
        for (uint32_t i = 0; i < std::size(GuestRoutine); ++i)
            WriteWord(GuestCode + i * 4, GuestRoutine[i]);
        WriteWord(GuestQueue + 4, count);
        WriteWord(GuestQueue, GAMECUBE_LOADER_CODE);
        WriteWord(FrameInterruptHandler, GuestCode);
        return true;
    }

    static void RequestMemory()
    {
        auto& loader = Loader();
        const auto allocate = FindAllocator();
        const auto heaps = Heaps();
        const auto best = std::max_element(heaps.begin(), heaps.end(), [](const Heap& a, const Heap& b) { return a.largestBlock < b.largestBlock; });
        if (best == heaps.end() || best->largestBlock < Image->size + HeapReserve)
            return;     // no room for the module: the game stays as it is
        loader.size = Image->size;
        loader.Allocate = allocate;
        loader.allocatorStart = allocate - 0x200;       // the functions of the heaps are next to each other
        loader.allocatorEnd = allocate + 0x300;
        loader.heap = uint32_t(best - heaps.begin());
        loader.request = ModuleRequestAllocate;
    }

    static void WriteModule(uint32_t block)
    {
        for (uint32_t i = 0; i < Image->size; i += 4)
            WriteWord(block + i, i < Image->codeSize ? Image->code[i / 4] : 0);
        for (uint32_t i = 0; i < Image->relocationCount; ++i)
        {
            const auto& relocation = Image->relocations[i];
            const auto target = block + relocation.target;
            const auto place = Pointer<void>(block + relocation.offset);
            auto half = [&](uint32_t value) { *static_cast<uint16_t*>(place) = powerpc::swap16(uint16_t(value)); };
            switch (relocation.type)
            {
            case ModuleRelocation::Word: *static_cast<uint32_t*>(place) = powerpc::swap32(target); break;
            case ModuleRelocation::High: half((target + 0x8000) >> 16); break;
            case ModuleRelocation::Upper: half(target >> 16); break;
            case ModuleRelocation::Low: half(target); break;
            }
        }
    }

public:
    static bool MemoryValid()
    {
        MEMORY_BASIC_INFORMATION info;
        if (GameMemoryStart != 0 && VirtualQuery(reinterpret_cast<LPCVOID>(GameMemoryStart), &info, sizeof(info)) &&
            uintptr_t(info.BaseAddress) == GameMemoryStart && IsGameMemory(info))
            return true;

        GameMemoryStart = 0;
        FindEmulatorMemory();
        return false;
    }

    template <typename T>
    static bool MemoryAddrValid(T addr)
    {
        MEMORY_BASIC_INFORMATION info;
        return addr != 0 && VirtualQuery((LPCVOID)addr, &info, sizeof(info)) != 0 && info.AllocationProtect == PAGE_READWRITE;
    }

    // Six characters. The number of the disc follows them: 0 for the first, 1 for the second.
    static std::string_view GameID()
    {
        if (MemoryAddrValid(GameMemoryStart))
            return std::string_view(reinterpret_cast<char*>(GameMemoryStart), 6);
        return {};
    }
};
