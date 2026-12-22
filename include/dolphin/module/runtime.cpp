// Part of every module: its header, the constructors of its global objects, and the functions the compiler expects.
// build-module.ps1 compiles it together with the module.
#include "injector.hpp"
#include <stddef.h>

extern "C"
{
    void* memcpy(void* destination, const void* source, size_t size)
    {
        auto to = static_cast<uint8_t*>(destination);
        auto from = static_cast<const uint8_t*>(source);
        while (size--)
            *to++ = *from++;
        return destination;
    }

    void* memmove(void* destination, const void* source, size_t size)
    {
        auto to = static_cast<uint8_t*>(destination);
        auto from = static_cast<const uint8_t*>(source);
        if (to <= from)
            return memcpy(destination, source, size);
        while (size--)
            to[size] = from[size];
        return destination;
    }

    void* memset(void* destination, int value, size_t size)
    {
        auto to = static_cast<uint8_t*>(destination);
        while (size--)
            *to++ = uint8_t(value);
        return destination;
    }

    int memcmp(const void* first, const void* second, size_t size)
    {
        auto a = static_cast<const uint8_t*>(first), b = static_cast<const uint8_t*>(second);
        for (; size; --size, ++a, ++b)
        {
            if (*a != *b)
                return *a - *b;
        }
        return 0;
    }

    typedef void (*Constructor)();
    extern const Constructor ConstructorsStart[], ConstructorsEnd[];

    ModuleHookList ModuleHooks;

    static void Start()
    {
        for (auto constructor = ConstructorsStart; constructor != ConstructorsEnd; ++constructor)
            (*constructor)();
        ModuleStart();
    }

    // Calls the function with the floating point registers saved, which the frame interrupt itself doesn't do: the
    // module can calculate with floats everywhere. Functions keep f14 to f31 themselves.
    __attribute__((naked)) static void WithFloats(void (*)())
    {
        // psq_st and psq_l with the first quantization register at 0: both halves as single values
        asm(".macro psq opcode, reg, offset\n"
            ".long (\\opcode << 26) | (\\reg << 21) | (1 << 16) | \\offset\n"
            ".endm\n"
            "stwu 1, -256(1)\n"
            "mflr 0\n"
            "stw 0, 260(1)\n"
            "mfmsr 5\n"
            "stw 5, 8(1)\n"
            "ori 5, 5, 0x2000\n"
            "mtmsr 5\n"
            "isync\n"
            "mfspr 5, 912\n"
            "stw 5, 12(1)\n"
            "li 5, 0\n"
            "mtspr 912, 5\n"
            ".irp reg, 0,1,2,3,4,5,6,7,8,9,10,11,12,13\n"
            "stfd \\reg, 16 + \\reg * 8(1)\n"
            "psq 60, \\reg, (128 + \\reg * 8)\n"
            ".endr\n"
            "mffs 0\n"
            "stfd 0, 240(1)\n"
            "mtctr 3\n"
            "bctrl\n"
            "li 5, 0\n"
            "mtspr 912, 5\n"
            "lfd 0, 240(1)\n"
            "mtfsf 255, 0\n"
            ".irp reg, 0,1,2,3,4,5,6,7,8,9,10,11,12,13\n"
            "psq 56, \\reg, (128 + \\reg * 8)\n"
            "lfd \\reg, 16 + \\reg * 8(1)\n"
            ".endr\n"
            "lwz 5, 12(1)\n"
            "mtspr 912, 5\n"
            "lwz 5, 8(1)\n"
            "mtmsr 5\n"
            "isync\n"
            "lwz 0, 260(1)\n"
            "mtlr 0\n"
            "addi 1, 1, 256\n"
            "blr");
    }

    static void HeaderStart()
    {
        WithFloats(Start);
    }

    static void HeaderFrame()
    {
        WithFloats(ModuleFrame);
    }

    // The hash and the size are filled in by build-module.ps1
    extern const ModuleHeader Header;
    __attribute__((used, section(".header"))) const ModuleHeader Header = { GAMECUBE_MODULE_MAGIC, 0, 0, HeaderStart, HeaderFrame, &ModuleHooks };
}
