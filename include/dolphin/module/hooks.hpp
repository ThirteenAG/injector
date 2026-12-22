#pragma once
#include <stddef.h>
#include "../ppc.hpp"

// Generates the code for hooks: moves instructions of the game to another address and builds the jumps and the frames
// that save the registers. It only needs the words and their address in the console's memory, so it also runs on a PC.
namespace powerpc
{
    enum class HookStatus : uint32_t
    {
        Ok,
        InvalidArgument,
        UnsupportedInstruction,     // can't run at another address
        OutOfRange,                 // too far away for the branch
        NoMemory,                   // the module's memory for generated code or its list of hooks is full
        Conflict,                   // the game's code is not what it was when the hook was created
    };

    inline const char* StatusName(HookStatus status)
    {
        switch (status)
        {
        case HookStatus::Ok: return "ok";
        case HookStatus::InvalidArgument: return "invalid argument";
        case HookStatus::UnsupportedInstruction: return "unsupported instruction";
        case HookStatus::OutOfRange: return "out of range";
        case HookStatus::NoMemory: return "no memory";
        case HookStatus::Conflict: return "conflict";
        }
        return "unknown";
    }

    // Values a callback in the middle of a function gets, and can change except for r1
    struct Context
    {
        uint32_t r0, r1, r2, r3, r4, r5, r6, r7, r8, r9, r10, r11, r12, r13, r14, r15;
        uint32_t r16, r17, r18, r19, r20, r21, r22, r23, r24, r25, r26, r27, r28, r29, r30, r31;
        uint32_t lr, ctr, cr, xer;
        // Only with the floating point registers saved
        double f0, f1, f2, f3, f4, f5, f6, f7, f8, f9, f10, f11, f12, f13, f14, f15;
        double f16, f17, f18, f19, f20, f21, f22, f23, f24, f25, f26, f27, f28, f29, f30, f31;
        float pairs[32][2];         // the second halves are used from here
        double fpscr;
        uint32_t gqr0;
    };

    // A branch reaches 32 MB in both directions
    inline bool IsNear(uint32_t from, uint32_t to)
    {
        return to - from + 0x02000000 < 0x04000000;
    }

    // Where a b, bl or conditional branch at the address goes, 0 for other instructions. The instruction is a number,
    // not in the order of the console's memory.
    inline uint32_t BranchTarget(uint32_t instruction, uint32_t address)
    {
        int32_t distance;
        if (instruction >> 26 == 18)
            distance = int32_t(instruction << 6) >> 6 & ~3;
        else if (instruction >> 26 == 16)
            distance = int16_t(instruction) & ~3;
        else
            return 0;
        return (instruction & 2 ? 0 : address) + distance;
    }

    class CodeWriter
    {
        uint32_t* words;
        uint32_t address;
        uint32_t capacity;
        uint32_t count = 0;

    public:
        HookStatus status = HookStatus::Ok;

        CodeWriter(uint32_t* words, uint32_t address, uint32_t capacity)
            : words(words), address(address), capacity(capacity)
        {
        }

        uint32_t Address() const
        {
            return address + count * 4;
        }

        uint32_t Count() const
        {
            return count;
        }

        void Fail(HookStatus error)
        {
            if (status == HookStatus::Ok)
                status = error;
        }

        void Write(uint32_t word)
        {
            if (count < capacity)
                words[count++] = word;
            else
                Fail(HookStatus::NoMemory);
        }

        // A far branch overwrites r12 and CTR. Functions don't expect values in them, except for the compiler's own
        // helpers, which are never that far away.
        void Branch(uint32_t target, bool link, bool scratchRegisters)
        {
            if (IsNear(Address(), target))
            {
                const auto distance = int32_t(target - Address());
                Write(link ? bl(distance) : b(distance));
            }
            else if (scratchRegisters || link)
            {
                Write(lis(r12, target >> 16));
                Write(ori(r12, r12, target & 0xFFFF));
                Write(mtctr(r12));
                Write(link ? bctrl() : bctr());
            }
            else
            {
                Fail(HookStatus::OutOfRange);
            }
        }
    };

    // The instructions at the address, moved to the writer's address. Branches keep their targets, also those between
    // the moved instructions. A moved call returns to the moved code, so that must stay as long as the call can return.
    // scratchRegisters: r12 and CTR have no value yet, as at the start of a function.
    inline void MoveInstructions(CodeWriter& writer, const uint32_t* words, uint32_t address, uint32_t count, bool scratchRegisters)
    {
        constexpr uint32_t Maximum = 16;
        if (count == 0 || count > Maximum || address % 4 != 0)
            return writer.Fail(HookStatus::InvalidArgument);

        auto isInside = [&](uint32_t target) { return target - address < count * 4; };
        // Where each instruction goes
        uint32_t moved[Maximum + 1];
        moved[0] = writer.Address();
        for (uint32_t i = 0; i < count; ++i)
        {
            const auto instruction = swap32(words[i]);
            const auto opcode = instruction >> 26;
            uint32_t size = 1;
            if (opcode == 18 || opcode == 16)
            {
                const auto target = BranchTarget(instruction, address + i * 4);
                if (!isInside(target) && !IsNear(moved[i], target))
                    size = 4;
                if (opcode == 16)
                    size += 2;
            }
            moved[i + 1] = moved[i] + size * 4;
        }

        for (uint32_t i = 0; i < count; ++i)
        {
            const auto instruction = swap32(words[i]);
            const auto opcode = instruction >> 26;
            if (opcode == 18 || opcode == 16)
            {
                auto target = BranchTarget(instruction, address + i * 4);
                const bool link = instruction & 1;
                // A call of the next instruction reads its own address
                if (link && isInside(target))
                    return writer.Fail(HookStatus::UnsupportedInstruction);
                if (isInside(target))
                    target = moved[(target - address) / 4];
                if (opcode == 16)
                {
                    // The condition goes past the branch around the real one
                    writer.Write(swap32((instruction & 0xFFFF0000) | 8));
                    writer.Write(b(int32_t(moved[i + 1] - writer.Address())));
                }
                writer.Branch(target, link, scratchRegisters);
            }
            else if (opcode == 17 || (opcode == 19 && (instruction >> 1 & 0x3FF) == 50))
            {
                return writer.Fail(HookStatus::UnsupportedInstruction);     // sc, rfi
            }
            else
            {
                writer.Write(words[i]);
            }
            if (writer.status == HookStatus::Ok && writer.Address() != moved[i + 1])
                return writer.Fail(HookStatus::InvalidArgument);
        }
    }

    // Whether the far jumps of an inline hook may use r12 and CTR: none of the instructions sets them
    inline bool KeepsScratchRegisters(const uint32_t* words, uint32_t count)
    {
        for (uint32_t i = 0; i < count; ++i)
        {
            const auto instruction = swap32(words[i]);
            if (instruction >> 26 == 16 || instruction >> 26 == 18)
                continue;
            if ((instruction & 0xFC1FFFFF) == 0x7C0903A6 || (instruction >> 21 & 31) == 12 || (instruction >> 16 & 31) == 12)
                return false;
        }
        return true;
    }

    // The callable original of an inline hook
    inline void WriteTrampoline(CodeWriter& writer, const uint32_t* words, uint32_t address, uint32_t count)
    {
        const bool scratchRegisters = KeepsScratchRegisters(words, count);
        MoveInstructions(writer, words, address, count, scratchRegisters);
        writer.Branch(address + count * 4, false, scratchRegisters);
    }

    // Calls callback(Context*), then runs the moved instructions and goes back behind them
    inline void WriteMidHook(CodeWriter& writer, uint32_t callback, const uint32_t* words, uint32_t address, uint32_t count, bool saveFloats, bool runOriginal)
    {
        constexpr int32_t At = 16;      // behind the caller's words of the frame
        constexpr int32_t Registers = At + int32_t(offsetof(Context, r0));
        constexpr int32_t Floats = At + int32_t(offsetof(Context, f0));
        constexpr int32_t Pairs = At + int32_t(offsetof(Context, pairs));
        constexpr int32_t Status = At + int32_t(offsetof(Context, fpscr));
        constexpr int32_t Quantization = At + int32_t(offsetof(Context, gqr0));
        constexpr int32_t GQR0 = 912;
        const int32_t frame = saveFloats ? (At + int32_t(sizeof(Context)) + 15) & ~15 : (Floats + 15) & ~15;

        writer.Write(stwu(r1, -frame, r1));
        writer.Write(stw(r0, Registers, r1));
        writer.Write(stmw(r2, Registers + 8, r1));
        writer.Write(addi(r0, r1, frame));
        writer.Write(stw(r0, Registers + 4, r1));
        writer.Write(mflr(r0));
        writer.Write(stw(r0, At + int32_t(offsetof(Context, lr)), r1));
        writer.Write(mfctr(r0));
        writer.Write(stw(r0, At + int32_t(offsetof(Context, ctr)), r1));
        writer.Write(mfcr(r0));
        writer.Write(stw(r0, At + int32_t(offsetof(Context, cr)), r1));
        writer.Write(mfxer(r0));
        writer.Write(stw(r0, At + int32_t(offsetof(Context, xer)), r1));
        if (saveFloats)
        {
            // The games calculate with both halves of the registers; stfd only stores the first one. The game's value
            // of the quantization register doesn't matter for the callback, but for the second halves.
            writer.Write(mfspr(r0, GQR0));
            writer.Write(stw(r0, Quantization, r1));
            writer.Write(li(r0, 0));
            writer.Write(mtspr(GQR0, r0));
            for (int32_t i = 0; i < 32; ++i)
            {
                writer.Write(stfd(FPRegisterID(i), Floats + i * 8, r1));
                writer.Write(psq_st(FPRegisterID(i), Pairs + i * 8, r1));
            }
            writer.Write(mffs(f0));
            writer.Write(stfd(f0, Status, r1));
        }
        writer.Write(addi(r3, r1, At));
        writer.Branch(callback, true, true);
        if (saveFloats)
        {
            writer.Write(li(r0, 0));
            writer.Write(mtspr(GQR0, r0));
            writer.Write(lfd(f0, Status, r1));
            writer.Write(swap32(0xFDFE058E));           // mtfsf 0xFF, f0
            for (int32_t i = 0; i < 32; ++i)
            {
                writer.Write(psq_l(FPRegisterID(i), Pairs + i * 8, r1));
                writer.Write(lfd(FPRegisterID(i), Floats + i * 8, r1));
            }
            writer.Write(lwz(r0, Quantization, r1));
            writer.Write(mtspr(GQR0, r0));
        }
        writer.Write(lwz(r0, At + int32_t(offsetof(Context, lr)), r1));
        writer.Write(mtlr(r0));
        writer.Write(lwz(r0, At + int32_t(offsetof(Context, ctr)), r1));
        writer.Write(mtctr(r0));
        writer.Write(lwz(r0, At + int32_t(offsetof(Context, cr)), r1));
        writer.Write(mtcr(r0));
        writer.Write(lwz(r0, At + int32_t(offsetof(Context, xer)), r1));
        writer.Write(mtxer(r0));
        writer.Write(lmw(r2, Registers + 8, r1));
        writer.Write(lwz(r0, Registers, r1));
        writer.Write(addi(r1, r1, frame));
        if (runOriginal)
            MoveInstructions(writer, words, address, count, false);
        writer.Branch(address + count * 4, false, false);
    }
}
