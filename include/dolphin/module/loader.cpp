// Runs on the console's processor, inside the game: gets the memory for the module from the game's memory manager,
// starts the module and calls it every frame. Compiled for a fixed address (module.h) into LoaderCode.h.
#include "module.h"

static LoaderData& loader = *reinterpret_cast<LoaderData*>(GAMECUBE_LOADER_DATA);

// The heaps of the console's operating system (OSAlloc.c), in every game's program
struct HeapCell
{
    HeapCell* previous;
    HeapCell* next;
    uint32_t size;
};

struct Heap
{
    int32_t size;               // below zero: not in use
    HeapCell* free;
    HeapCell* allocated;
};

struct Heaps
{
    Heap* first;
    int32_t count;
};

struct Thread
{
    uint8_t gap000[0x84];
    uint32_t returnAddress;
    uint8_t gap088[0x110];
    uint32_t programCounter;
    uint8_t gap19C[0x160];
    Thread* next;
};
static_assert(__builtin_offsetof(Thread, programCounter) == 0x198 && __builtin_offsetof(Thread, next) == 0x2FC);

__attribute__((noinline)) static bool Allocating(const Thread* thread)
{
    const auto start = loader.allocatorStart, size = loader.allocatorEnd - start;
    return thread->programCounter - start < size || thread->returnAddress - start < size;
}

// The second instruction of the allocation function reads the first of the two variables, lwz r3, heaps(r13)
static const Heaps& GetHeaps()
{
    uint32_t variables;
    asm("mr %0, 13" : "=r"(variables));
    return *reinterpret_cast<const Heaps*>(variables + reinterpret_cast<const int16_t*>(loader.Allocate)[3]);
}

static bool BlockAllocated()
{
    for (auto cell = GetHeaps().first[loader.heap].allocated; cell; cell = cell->next)
    {
        if (reinterpret_cast<uint32_t>(cell) + 0x20 == loader.block)
            return true;
    }
    return false;
}

__attribute__((noinline)) static void InvalidateCode(uint32_t address, uint32_t size)
{
    for (uint32_t line = address & ~31; line < address + size; line += 32)
        asm volatile("dcbf 0, %0\n sync\n icbi 0, %0" :: "r"(line) : "memory");
    asm volatile("sync\n isync");
}

// Also works for another version's module, and does nothing where the game's code was loaded again
static void RemoveHooks()
{
    const auto header = reinterpret_cast<const ModuleHeader*>(loader.block);
    if (header->magic != GAMECUBE_MODULE_MAGIC || uint32_t(header->hooks) - loader.block >= header->size)
        return;
    for (uint32_t i = 0; i < header->hooks->count && i < GAMECUBE_MODULE_HOOKS; ++i)
    {
        const auto& hook = header->hooks->hooks[i];
        const auto instruction = reinterpret_cast<volatile uint32_t*>(hook.address);
        if (*instruction == hook.replacement)
        {
            *instruction = hook.original;
            InvalidateCode(hook.address, 4);
        }
    }
}

extern "C" __attribute__((used, section(".text.entry"))) void LoaderFrame(uint32_t interrupt, void* context)
{
    bool idle = loader.Allocate && !Allocating(static_cast<const Thread*>(context));
    for (auto thread = *reinterpret_cast<const Thread* const*>(0x800000DC); thread && idle; thread = thread->next)
        idle = !Allocating(thread);

    if (idle)
    {
        const auto request = loader.request;
        // The game can give up its heap, and with it the block
        if (request == ModuleRequestRemove || (loader.block && !BlockAllocated()))
        {
            RemoveHooks();
            loader.block = 0;
            loader.status = ModuleStatusNone;
            loader.request = ModuleRequestNone;
        }
        else if (request == ModuleRequestAllocate)
        {
            loader.block = reinterpret_cast<uint32_t>(loader.Allocate(loader.heap, loader.size));
            loader.status = loader.block ? ModuleStatusAllocated : ModuleStatusNoMemory;
            loader.request = ModuleRequestNone;
        }
        else if (request == ModuleRequestStart)
        {
            InvalidateCode(loader.block, loader.size);
            loader.request = ModuleRequestNone;
            loader.status = ModuleStatusRunning;
            reinterpret_cast<const ModuleHeader*>(loader.block)->Start();
        }
    }

    // The game clears a heap it has given up, from the start: without the header there is no module any more
    const auto header = reinterpret_cast<const ModuleHeader*>(loader.block);
    if (loader.status == ModuleStatusRunning && header->magic == GAMECUBE_MODULE_MAGIC)
        header->Frame();
    loader.FrameInterruptHandler(interrupt, context);
}
