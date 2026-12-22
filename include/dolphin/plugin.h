#pragma once
#include "dolphin.h"
#ifdef ASI_OVERLAY
#include "Shared/Dolphin/overlay.h"
#endif
#include <array>
#include <thread>

// What the plugins for GameCube games in Dolphin have in common. A C++ module (module/module.h) is placed in the game's
// memory and changes the game from inside. A thread watches the emulated memory: when one of the plugin's discs runs, it
// loads the module, finds the places to change by pattern and writes their addresses into the module's data. The module
// sets its hooks there, again whenever the original code is back (after a reset, a disc change or a loaded state).
// Several plugins can be loaded in one Dolphin: each one only touches the memory while one of its own discs runs.

// Big-endian words in the emulated memory
namespace DolphinGame
{
    inline uint32_t Word(const uint32_t* p)
    {
        return powerpc::swap32(*p);
    }

    inline void SetWord(uint32_t* p, uint32_t word)
    {
        *p = powerpc::swap32(word);
    }

    inline uint32_t Address(const void* p)
    {
        return Dolphin::Address(p);
    }

    // The function a bl instruction calls, 0 for any other instruction
    inline uint32_t CallTarget(const uint32_t* p)
    {
        const auto instruction = Word(p);
        if ((instruction & 0xFC000003) != 0x48000001)
            return 0;
        return Address(p) + (int32_t(instruction << 6) >> 6 & ~3);
    }
}

// The developer overlay's page (overlay.h, Debug builds only) can need the module when no setting does, and can keep the
// speed limit off
namespace DolphinGame
{
    inline bool ModuleWanted()
    {
#ifdef ASI_OVERLAY
        return DolphinOverlay::moduleWanted;
#else
        return false;
#endif
    }

    inline bool SpeedLimitOff()
    {
#ifdef ASI_OVERLAY
        return DolphinOverlay::unlimited;
#else
        return false;
#endif
    }
}

// ModuleData is the type of the module's structure Data. It has the fields skipIntro, doorSkip, changes and loading.
template <typename ModuleData>
class DolphinPlugin
{
protected:
    std::atomic<bool> skipIntro;            // MAIN.SkipIntro
    std::atomic<bool> doorSkip;             // MAIN.DoorSkip
    std::atomic<bool> unthrottleLoading;    // MAIN.UnthrottleEmuDuringDoorSkip
    bool lightSync = false;                 // MAIN.LightSyncRGB

    // Only while the module is loaded
    static ModuleData& Data()
    {
        return Dolphin::ModuleData<ModuleData>();
    }

    // The module sets its hooks at the addresses in its data, also again
    static void SetHooks()
    {
        Data().changes = Data().changes + 1;
    }

    // Whether one of the plugin's discs runs
    virtual bool Detect() = 0;
    // Whether the start-up screens' code is hooked, all of it
    virtual bool IntroHooked() = 0;
    // Looks for the start-up screens' code and calls SetHooks for what it finds. No hooks while the game can still give
    // up the heap the module is in; then the module is loaded again.
    virtual void FindIntro() = 0;
    // Called every pass while door skip, faster loading or the lighting needs the game's room code. moduleLoaded: Data
    // can be used. retry: the memory may be searched, which happens once a second.
    virtual void UpdateRooms(bool moduleLoaded, bool retry) = 0;
    // Nothing is known about the running game any more
    virtual void Forget() = 0;

private:
    std::array<char, 6> disc{};
    bool moduleUsed = false;
    bool introSkipped = false;
    ULONGLONG bootUntil = 0;        // the first seconds of the disc, until its start-up screens are changed
    ULONGLONG nextIntroSearch = 0;
    ULONGLONG nextSearch = 0;

    void Reset()
    {
        disc = {};
        moduleUsed = false;
        introSkipped = false;
        bootUntil = 0;
        nextIntroSearch = 0;
        nextSearch = 0;
        Forget();
    }

    // While the module reports that the game loads the next room, the emulation runs without its speed limit
    void RunLoading()
    {
        if (!unthrottleLoading || !Dolphin::ModuleRunning() || !Data().loading)
            return;
        while (Dolphin::MemoryAddrValid(Dolphin::GameMemoryStart) && Dolphin::ModuleRunning() && Data().loading)
        {
            Dolphin::SetSpeedLimitDisabled(true);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        Dolphin::SetSpeedLimitDisabled(DolphinGame::SpeedLimitOff());
    }

    void Update()
    {
        if (!Dolphin::MemoryValid() || !Detect())
        {
            Reset();
            return;
        }

        const auto id = Dolphin::GameID();
        if (id != std::string_view(disc.data(), disc.size()))
        {
            Reset();
            std::memcpy(disc.data(), id.data(), disc.size());
            bootUntil = GetTickCount64() + 20000;
        }

        bool loaded = false;
        if (skipIntro || doorSkip || unthrottleLoading || moduleUsed || DolphinGame::ModuleWanted())
        {
            moduleUsed = true;
            const auto state = Dolphin::UpdateModule();
            loaded = state != Dolphin::ModuleState::NotReady;
            if (loaded)
            {
                Data().skipIntro = skipIntro;
                Data().doorSkip = doorSkip;
                introSkipped = IntroHooked();
                if (skipIntro && !introSkipped && (GetTickCount64() < bootUntil || GetTickCount64() >= nextIntroSearch))
                {
                    nextIntroSearch = GetTickCount64() + 1000;
                    FindIntro();
                }
            }
            if (state == Dolphin::ModuleState::Loaded)
                Dolphin::StartModule();
        }

        if (!doorSkip && !unthrottleLoading && !lightSync)
            return;
        const bool retry = GetTickCount64() >= nextSearch;
        if (retry)
            nextSearch = GetTickCount64() + 1000;
        UpdateRooms(loaded, retry);
        if (loaded)
            RunLoading();
    }

    // The emulated memory can go away while it is read (the emulation stops): that pass ends and the next one starts
    // over
    void GuardedUpdate()
    {
        __try
        {
            Update();
        }
        __except ((GetExceptionCode() == EXCEPTION_ACCESS_VIOLATION) ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH)
        {
            Reset();
        }
    }

    void Run()
    {
        while (true)
        {
            // The start-up screens begin as soon as their code is loaded: until then it is looked for often. Shortly
            // after its start the game also brings its own frame interrupt handler back.
            const bool booting = skipIntro && GetTickCount64() < bootUntil;
            const int delay = booting && !introSkipped ? 2 : booting || unthrottleLoading ? 10 : 100;
            std::this_thread::sleep_for(std::chrono::milliseconds(delay));
            GuardedUpdate();
        }
    }

public:
    // Reads the settings, also whenever they change, and starts the thread. The plugin object is never destroyed.
    template <typename Settings>
    void Start(Settings& settings, const ModuleImage& module)
    {
        lightSync = settings.Bool("MAIN.LightSyncRGB");
        Dolphin::SetModule(module);
        auto readSettings = [this, &settings]()
        {
            skipIntro = settings.Bool("MAIN.SkipIntro");
            doorSkip = settings.Bool("MAIN.DoorSkip");
            unthrottleLoading = settings.Bool("MAIN.UnthrottleEmuDuringDoorSkip");
            // Nothing runs until one of the settings is on
            static bool started = false;
            if (!started && (skipIntro || doorSkip || unthrottleLoading || lightSync || DolphinGame::ModuleWanted()))
            {
                started = true;
                std::thread([this]() { Run(); }).detach();
            }
        };
        for (const auto id : { "MAIN.SkipIntro", "MAIN.DoorSkip", "MAIN.UnthrottleEmuDuringDoorSkip" })
            settings.OnChange(id, readSettings);
        readSettings();
    }
};
