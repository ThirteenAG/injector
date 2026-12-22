#pragma once
#include "module.h"
#include "hooks.hpp"

// Changes the running game from inside the module, with the names of injector for PC, PSP and PS2 games. Addresses are
// those of the console's memory. A changed instruction is made visible to the processor right away, and is kept in the
// list the loader uses to take the hooks out again. To be used from ModuleStart and ModuleFrame: there the game's code
// can't be interrupted halfway through the changed instructions.
#ifndef MODULE_CODE_POOL
#define MODULE_CODE_POOL 8192       // bytes for the generated code of all hooks
#endif

namespace injector
{
    using powerpc::HookStatus;
    using powerpc::StatusName;

    struct HookFailure
    {
        uint32_t address = 0;
        HookStatus status = HookStatus::Ok;
    };

    namespace detail
    {
        extern "C" ModuleHookList ModuleHooks;

        inline HookStatus last_status = HookStatus::Ok;
        inline HookFailure first_failure;

        inline HookStatus record(HookStatus status, uint32_t address)
        {
            last_status = status;
            if (status != HookStatus::Ok && first_failure.status == HookStatus::Ok)
                first_failure = { address, status };
            return status;
        }

        template <typename T>
        uint32_t address(T value)
        {
            if constexpr (__is_pointer(T))
                return reinterpret_cast<uint32_t>(value);
            else
                return uint32_t(value);
        }

        inline volatile uint32_t* word(uint32_t address)
        {
            return reinterpret_cast<volatile uint32_t*>(address);
        }

        inline void invalidate_code(uint32_t address, uint32_t size)
        {
            for (uint32_t line = address & ~31u; line < address + size; line += 32)
                asm volatile("dcbf 0, %0\n sync\n icbi 0, %0" :: "r"(line) : "memory");
            asm volatile("sync\n isync");
        }

        inline ModuleHook* find(uint32_t address)
        {
            for (uint32_t i = 0; i < ModuleHooks.count; ++i)
            {
                if (ModuleHooks.hooks[i].address == address)
                    return &ModuleHooks.hooks[i];
            }
            return nullptr;
        }

        // The game's instruction, also where a hook is
        inline uint32_t original_word(uint32_t address)
        {
            const auto hook = find(address);
            return hook && hook->replacement == *word(address) ? hook->original : *word(address);
        }

        inline HookStatus change(uint32_t address, uint32_t instruction)
        {
            if (address % 4 != 0 || address < 0x80000000)
                return HookStatus::InvalidArgument;
            auto hook = find(address);
            if (!hook)
            {
                if (ModuleHooks.count == GAMECUBE_MODULE_HOOKS)
                    return HookStatus::NoMemory;
                hook = &ModuleHooks.hooks[ModuleHooks.count];
                hook->address = address;
                hook->original = *word(address);
                ++ModuleHooks.count;
            }
            else if (*word(address) != hook->replacement)
            {
                hook->original = *word(address);        // the game loaded its code again
            }
            hook->replacement = instruction;
            if (*word(address) != instruction)
            {
                *word(address) = instruction;
                invalidate_code(address, 4);
            }
            return HookStatus::Ok;
        }

        // Does nothing where the game loaded other code meanwhile
        inline void restore(uint32_t address)
        {
            const auto hook = find(address);
            if (!hook)
                return;
            if (*word(address) == hook->replacement)
            {
                *word(address) = hook->original;
                invalidate_code(address, 4);
            }
            *hook = ModuleHooks.hooks[--ModuleHooks.count];
        }

        // Generated code: blocks one after the other, each with its size in front
        struct pool_block
        {
            uint32_t size : 31;     // in words, with this one
            uint32_t used : 1;
        };
        inline uint32_t pool[MODULE_CODE_POOL / 4];

        inline uint32_t* allocate_code(uint32_t words)
        {
            constexpr uint32_t Count = MODULE_CODE_POOL / 4;
            const auto size = words + 1;
            for (uint32_t at = 0; at < Count;)
            {
                const auto block = reinterpret_cast<pool_block*>(pool + at);
                if (block->size == 0)
                    *block = { Count - at, 0 };
                if (!block->used)
                {
                    // Free blocks behind it belong to it
                    while (at + block->size < Count)
                    {
                        const auto next = reinterpret_cast<const pool_block*>(pool + at + block->size);
                        if (next->used)
                            break;
                        block->size += next->size;
                    }
                    if (block->size >= size)
                    {
                        if (block->size > size)
                            *reinterpret_cast<pool_block*>(pool + at + size) = { block->size - size, 0 };
                        *block = { size, 1 };
                        return pool + at + 1;
                    }
                }
                at += block->size;
            }
            return nullptr;
        }

        inline void free_code(uint32_t* code)
        {
            if (code)
                reinterpret_cast<pool_block*>(code - 1)->used = 0;
        }
    }

    inline HookStatus LastError()
    {
        return detail::last_status;
    }

    inline HookFailure FirstFailure()
    {
        return detail::first_failure;
    }

    // Whether the module's change is there: false once the game has loaded its code again
    template <typename Address>
    bool IsHooked(Address address)
    {
        const auto hook = detail::find(detail::address(address));
        return hook && hook->replacement == *detail::word(hook->address);
    }

    class memory_pointer
    {
        uint32_t value = 0;

    public:
        struct pointer
        {
            uint32_t value;

            template <typename T>
            operator T*() const
            {
                return reinterpret_cast<T*>(value);
            }
        };

        memory_pointer() = default;

        explicit memory_pointer(uint32_t value)
            : value(value)
        {
        }

        memory_pointer operator+(int32_t offset) const
        {
            return memory_pointer(value + offset);
        }

        pointer get() const
        {
            return { value };
        }

        template <typename T>
        T* get(int32_t offset = 0) const
        {
            return reinterpret_cast<T*>(value + offset);
        }

        uint32_t as_int() const
        {
            return value;
        }

        explicit operator bool() const
        {
            return value != 0;
        }
    };

    template <typename Function>
    struct hook_back
    {
        Function fun = nullptr;
    };

    template <typename T, typename Address>
    T ReadMemory(Address address)
    {
        T value;
        __builtin_memcpy(&value, reinterpret_cast<const void*>(detail::address(address)), sizeof(T));
        return value;
    }

    // Data. It stays when the module is removed from the game.
    template <typename T, typename Address>
    void WriteMemory(Address address, T value)
    {
        __builtin_memcpy(reinterpret_cast<void*>(detail::address(address)), &value, sizeof(T));
    }

    // An instruction, or a word of the game's data that has to get its original value back with the hooks
    template <typename Address>
    HookStatus WriteInstr(Address address, uint32_t instruction)
    {
        const auto site = detail::address(address);
        return detail::record(detail::change(site, instruction), site);
    }

    template <typename Address>
    void RestoreInstr(Address address)
    {
        detail::restore(detail::address(address));
    }

    // The size is in bytes
    template <typename Address>
    HookStatus MakeNOP(Address address, uint32_t size = 4)
    {
        const auto site = detail::address(address);
        if (size == 0 || size % 4 != 0)
            return detail::record(HookStatus::InvalidArgument, site);
        for (uint32_t i = 0; i < size; i += 4)
        {
            if (const auto status = WriteInstr(site + i, powerpc::nop()); status != HookStatus::Ok)
                return status;
        }
        return HookStatus::Ok;
    }

    template <typename Address>
    HookStatus MakeRET(Address address)
    {
        return WriteInstr(address, powerpc::blr());
    }

    template <typename Address>
    memory_pointer GetBranchDestination(Address address)
    {
        const auto site = detail::address(address);
        return memory_pointer(powerpc::BranchTarget(*detail::word(site), site));
    }

    template <typename Address, typename Target>
    HookStatus MakeJMP(Address address, Target target)
    {
        const auto site = detail::address(address), destination = detail::address(target);
        if (!powerpc::IsNear(site, destination))
            return detail::record(HookStatus::OutOfRange, site);
        return WriteInstr(site, powerpc::b(int32_t(destination - site)));
    }

    // Replaces the function a bl instruction calls and returns the game's one, also when the call is already replaced
    template <typename Address, typename Target>
    memory_pointer MakeCALL(Address address, Target target)
    {
        const auto site = detail::address(address), destination = detail::address(target);
        const auto instruction = detail::original_word(site);
        if ((instruction & 0xFC000001) != 0x48000001)
        {
            detail::record(HookStatus::UnsupportedInstruction, site);
            return {};
        }
        if (!powerpc::IsNear(site, destination))
        {
            detail::record(HookStatus::OutOfRange, site);
            return {};
        }
        if (WriteInstr(site, powerpc::bl(int32_t(destination - site))) != HookStatus::Ok)
            return {};
        return memory_pointer(powerpc::BranchTarget(instruction, site));
    }
}
