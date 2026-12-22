// The code generator of include/dolphin/module/hooks.hpp, built for the PC and called by run.py
#include <dolphin/module/hooks.hpp>
#define EXPORT extern "C" __declspec(dllexport)
using namespace powerpc;

EXPORT uint32_t Move(uint32_t* out, uint32_t address, uint32_t capacity, const uint32_t* words, uint32_t from, uint32_t count, int scratch, uint32_t* size)
{
    CodeWriter writer(out, address, capacity);
    MoveInstructions(writer, words, from, count, scratch != 0);
    *size = writer.Count();
    return uint32_t(writer.status);
}

EXPORT uint32_t Trampoline(uint32_t* out, uint32_t address, uint32_t capacity, const uint32_t* words, uint32_t from, uint32_t count, uint32_t* size)
{
    CodeWriter writer(out, address, capacity);
    WriteTrampoline(writer, words, from, count);
    *size = writer.Count();
    return uint32_t(writer.status);
}

EXPORT uint32_t Mid(uint32_t* out, uint32_t address, uint32_t capacity, uint32_t callback, const uint32_t* words, uint32_t from, uint32_t count, int floats, int original, uint32_t* size)
{
    CodeWriter writer(out, address, capacity);
    WriteMidHook(writer, callback, words, from, count, floats != 0, original != 0);
    *size = writer.Count();
    return uint32_t(writer.status);
}

EXPORT uint32_t Target(uint32_t instruction, uint32_t address)
{
    return BranchTarget(instruction, address);
}

// Every encoder the generator and the float code use, to compare with a disassembler
EXPORT uint32_t Encoded(uint32_t* out)
{
    const uint32_t words[] =
    {
        nop(), blr(), li(r3, -5), add(r3, r4, r5), addi(r3, r4, -8), ori(r12, r12, 0xBEEF), lis(r12, 0x8123), mfcr(r0), mtcr(r7),
        mflr(r0), mtlr(r31), mfctr(r4), mtctr(r12), mfxer(r9), mtxer(r10), mfspr(r0, 912), mtspr(912, r5), bctr(), bctrl(),
        b(0x1000), bl(-0x1000), lwz(r3, -4, r1), stw(r3, 0x20, r1), stwu(r1, -64, r1), lmw(r2, 24, r1), stmw(r2, 24, r1),
        lfd(f31, 408, r1), stfd(f14, 16, r1), psq_l(f13, 232, r1), psq_st(f31, 664, r1), mffs(f0), fadd(f1, f2, f3), fsub(f1, f2, f3),
        fmul(f1, f2, f3), fdiv(f1, f2, f3), fadds(f1, f2, f3), fsubs(f1, f2, f3), fmuls(f1, f2, f3), fdivs(f1, f2, f3), fmr(f1, f2),
        subf(r3, r4, r5), _or(r3, r4, r4), mullw(r3, r4, r5), extsh(r3, r4), divw(r3, r4, r5), fmadds(f1, f2, f3, f4),
    };
    for (uint32_t i = 0; i < _countof(words); ++i)
        out[i] = words[i];
    return _countof(words);
}
