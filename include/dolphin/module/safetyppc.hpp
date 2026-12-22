#pragma once
#include "injector.hpp"

// Hooks of functions and of single instructions, with the names of SafetyHook. A hook is taken out when its object is
// destroyed or gets another hook, so objects belong in global or static variables. Not while the game or the module
// still runs through the hook's code: check injector::IsHooked before a hook is created again.
namespace safetyppc
{
    using Context = powerpc::Context;
    using Status = powerpc::HookStatus;

    struct Options
    {
        // The game's instructions the hook replaces. One is enough: a branch is a single instruction. The game must not
        // jump to one behind the first.
        uint32_t instructions = 1;
        // Also gives the callback the floating point registers. Without them it must not calculate with floats. In code
        // that runs in an interrupt they can't be saved.
        bool floats = true;
        // Whether the replaced instructions run after the callback
        bool execute_original = true;
    };

    class Hook;

    // The game calls the replacement instead of the function at the address
    template <typename Address, typename Function>
    Hook create_inline(Address address, Function replacement, Options options = {});

    // Calls a lambda without captures, [](safetyppc::Context& regs) { ... }, before the instruction at the address
    template <typename Address, typename Callback>
    Hook create_mid(Address address, Callback callback, Options options = {});

    class Hook
    {
        uint32_t site = 0;
        uint32_t* code = nullptr;
        uint32_t replaced = 0;
        Status status = Status::InvalidArgument;

        // Prepared in the pool, live once the last instruction of the game is changed
        template <typename Write>
        void Create(uint32_t address, uint32_t count, uint32_t entry, Write write)
        {
            using namespace injector;
            reset();
            site = address;
            constexpr uint32_t Maximum = 16;
            if (count == 0 || count > Maximum || address % 4 != 0 || address < 0x80000000)
            {
                status = detail::record(Status::InvalidArgument, site);
                return;
            }
            uint32_t original[Maximum];
            for (uint32_t i = 0; i < count; ++i)
                original[i] = detail::original_word(site + i * 4);

            static uint32_t buffer[256];
            auto generate = [&](uint32_t* words)
            {
                powerpc::CodeWriter writer(words, detail::address(words), 256);
                write(writer, original);
                status = writer.status;
                return writer.Count();
            };
            // Once for the size; the pool is close to it, so the branches need the same instructions
            const auto size = generate(buffer);
            if (status == Status::Ok && !(code = detail::allocate_code(size)))
                status = Status::NoMemory;
            if (status == Status::Ok && generate(code) != size)
                status = Status::OutOfRange;
            if (status == Status::Ok)
            {
                detail::invalidate_code(detail::address(code), size * 4);
                Install(entry ? entry : detail::address(code), count);
            }
            if (status != Status::Ok)
            {
                detail::free_code(code);
                code = nullptr;
            }
            detail::record(status, site);
        }

        void Install(uint32_t entry, uint32_t count)
        {
            using namespace injector;
            uint32_t words[4];
            powerpc::CodeWriter writer(words, site, count < 4 ? count : 4);
            writer.Branch(entry, false, count >= 4);
            status = writer.status == Status::NoMemory ? Status::OutOfRange : writer.status;
            // The jump comes last: until then the game runs its own instructions
            for (uint32_t i = writer.Count(); status == Status::Ok && i-- > 0;)
            {
                status = detail::change(site + i * 4, words[i]);
                if (status == Status::Ok)
                    ++replaced;
            }
            if (status != Status::Ok)
                Restore();
        }

        void Restore()
        {
            for (uint32_t i = 0; i < 4 && replaced; ++i)
                injector::detail::restore(site + i * 4);
            replaced = 0;
        }

        void Take(Hook& other)
        {
            site = other.site;
            code = other.code;
            replaced = other.replaced;
            status = other.status;
            other.code = nullptr;
            other.replaced = 0;
            other.status = Status::InvalidArgument;
        }

    public:
        Hook() = default;

        // create_inline and create_mid
        __attribute__((noinline)) static Hook Inline(uint32_t address, uint32_t replacement, const Options& options)
        {
            Hook hook;
            hook.Create(address, options.instructions, replacement, [&](powerpc::CodeWriter& writer, const uint32_t* original)
            {
                powerpc::WriteTrampoline(writer, original, address, options.instructions);
            });
            return hook;
        }

        __attribute__((noinline)) static Hook Mid(uint32_t address, uint32_t callback, const Options& options)
        {
            Hook hook;
            hook.Create(address, options.instructions, 0, [&](powerpc::CodeWriter& writer, const uint32_t* original)
            {
                powerpc::WriteMidHook(writer, callback, original, address, options.instructions, options.floats, options.execute_original);
            });
            return hook;
        }

        Hook(const Hook&) = delete;
        Hook& operator=(const Hook&) = delete;

        Hook(Hook&& other)
        {
            Take(other);
        }

        Hook& operator=(Hook&& other)
        {
            if (this != &other)
            {
                if (site == other.site && other)
                    replaced = 0;       // the new hook has already taken the place of this one
                reset();
                Take(other);
            }
            return *this;
        }

        ~Hook()
        {
            reset();
        }

        __attribute__((noinline)) void reset()
        {
            Restore();
            injector::detail::free_code(code);
            code = nullptr;
            status = Status::InvalidArgument;
        }

        explicit operator bool() const
        {
            return code != nullptr;
        }

        Status error() const
        {
            return status;
        }

        // The function without the hook
        template <typename Function>
        Function original() const
        {
            return reinterpret_cast<Function>(code);
        }

        template <typename Return = void, typename... Args>
        Return call(Args... args) const
        {
            return original<Return (*)(Args...)>()(args...);
        }
    };
    using InlineHook = Hook;
    using MidHook = Hook;

    template <typename Address, typename Function>
    Hook create_inline(Address address, Function replacement, Options options)
    {
        return Hook::Inline(injector::detail::address(address), injector::detail::address(replacement), options);
    }

    template <typename Address, typename Callback>
    Hook create_mid(Address address, Callback, Options options)
    {
        static_assert(__is_empty(Callback), "the callback can't have captures");
        void (*const invoke)(Context*) = [](Context* regs) { Callback{}(*regs); };
        return Hook::Mid(injector::detail::address(address), injector::detail::address(invoke), options);
    }
}
