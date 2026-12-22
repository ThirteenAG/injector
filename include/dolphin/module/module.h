#pragma once
#include <stdint.h>

// A module is a C++ program for the GameCube's processor that the plugin places in the running game's memory. This
// header is included on both sides: by the module (big-endian, compiled by build-module.ps1) and by the plugin.
//
// The game's own memory manager provides the block for the module. A small loader (loader.cpp) asks for it: the
// console's processor has no exceptions at 0x80001000-0x800012FF, so the games leave that memory unused, and the
// loader fits there. It runs as the game's frame interrupt handler, before the game's own.
//
// Everything about the module is kept in the game's memory, so a save state contains the block, the module's data and
// its hooks together. A state can be loaded by a plugin with another module, or without the plugin. To keep those
// working, the structures in this header don't change: new fields only at the end.
#define GAMECUBE_LOADER_DATA 0x80001000
#define GAMECUBE_LOADER_CODE 0x80001040
#define GAMECUBE_LOADER_END 0x80001300

#define GAMECUBE_LOADER_MAGIC 0x46464C44    // FFLD
#define GAMECUBE_MODULE_MAGIC 0x46464D44    // FFMD

#ifdef __powerpc__
typedef uint32_t GameWord;
#define GAME_FUNCTION(result, name, ...) result (*name)(__VA_ARGS__)
#define GAME_POINTER(type, name) type* name
#else
#include "../ppc.hpp"

// A big-endian word in the game's memory
class GameWord
{
    uint32_t value;

public:
    operator uint32_t() const
    {
        return powerpc::swap32(*const_cast<const volatile uint32_t*>(&value));
    }

    GameWord& operator=(uint32_t word)
    {
        *const_cast<volatile uint32_t*>(&value) = powerpc::swap32(word);
        return *this;
    }
};
#define GAME_FUNCTION(result, name, ...) GameWord name
#define GAME_POINTER(type, name) GameWord name
#endif

enum ModuleRequest : uint32_t
{
    ModuleRequestNone,
    ModuleRequestAllocate,      // take a block of LoaderData::size from LoaderData::heap
    ModuleRequestStart,         // the module is in the block: run it
    ModuleRequestRemove,        // take the module's hooks out of the game and forget it
};

enum ModuleStatus : uint32_t
{
    ModuleStatusNone,
    ModuleStatusAllocated,
    ModuleStatusNoMemory,
    ModuleStatusRunning,
};

// At GAMECUBE_LOADER_DATA
struct LoaderData
{
    GAME_FUNCTION(void, FrameInterruptHandler, uint32_t interrupt, void* context);  // the game's own
    GameWord magic;
    GameWord request;           // written by the plugin, cleared by the loader
    GameWord status;            // written by the loader
    GameWord size;              // of the module with its variables
    GAME_FUNCTION(void*, Allocate, int heap, uint32_t size);                        // OSAllocFromHeap
    GameWord allocatorStart;    // the code of the game's memory manager: nothing is allocated while a thread is in it
    GameWord allocatorEnd;
    GameWord heap;              // chosen by the plugin
    GameWord block;
};

// An instruction of the game that the module has changed
struct ModuleHook
{
    GameWord address;
    GameWord original;
    GameWord replacement;
};

#define GAMECUBE_MODULE_HOOKS 128

struct ModuleHookList
{
    GameWord count;
    ModuleHook hooks[GAMECUBE_MODULE_HOOKS];
};

// At the start of the block
struct ModuleHeader
{
    GameWord magic;
    GameWord hash;                              // of the module's sources
    GameWord size;                              // of the block
    GAME_FUNCTION(void, Start);
    GAME_FUNCTION(void, Frame);
    GAME_POINTER(ModuleHookList, hooks);
};

#ifdef __powerpc__
// What a module defines. Both run in the frame interrupt, where the game's own code can't be interrupted halfway.
extern "C" void ModuleStart();  // once, after the constructors of the global objects; the plugin has filled in Data
extern "C" void ModuleFrame();  // every frame, before the game's frame interrupt handler
#else
// Where the module's code contains addresses in the block, which is only known in the running game
struct ModuleRelocation
{
    enum : uint32_t
    {
        Word,                   // the address
        High,                   // the upper half for a signed lower half (@ha)
        Upper,                  // the upper half (@h)
        Low,                    // the lower half (@l)
    };

    uint32_t type : 2;
    uint32_t offset : 30;       // of the word or half
    uint32_t target;            // offset in the block
};

// The generated ModuleCode.h describes the module with this
struct ModuleImage
{
    const uint32_t* code;       // instructions and initialized variables
    uint32_t codeSize;          // in bytes
    const ModuleRelocation* relocations;
    uint32_t relocationCount;
    uint32_t size;              // with the variables that start as zero
    uint32_t hash;
    uint32_t data;              // offset of the structure Data, shared with the plugin
    uint32_t dataSize;
};
#endif
