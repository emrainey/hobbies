#include <array>
#include <cstddef>
#include <limits>
#include <sstream>
#include <stdexcept>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <isa/cpu.hpp>
#include <isa/instructions.hpp>

class InstructionTest : public testing::Test {
protected:
    static constexpr uint32_t kMemoryBase = 0x10000000U;
    static constexpr uint32_t kMemoryEnd = 0x1000FFFFU;
    static constexpr uint32_t kCodeAddress = 0x10000100U;
    static constexpr uint32_t kInstructionFaultHandler = 0x10000200U;
    static constexpr uint32_t kTripHandler = 0x10000210U;
    static constexpr uint32_t kSystemCallHandler = 0x10000220U;
    static constexpr uint32_t kPrivilegeHandler = 0x10000228U;
    static constexpr uint32_t kSafeHandler = 0x10000230U;
    static constexpr uint32_t kDataAddress = 0x10000300U;

    isa::Processor cpu;
    isa::TightlyCoupledMemory memory{isa::Range{kMemoryBase, kMemoryEnd}};

    InstructionTest() {
        EXPECT_TRUE(cpu.AddTightlyCoupledMemory(memory));
    }

    void SetUp() override {
        cpu.Reset();

        auto& special = cpu.GetSpecial();
        special.vector_table_address_ = isa::Address{kMemoryBase};
        special.program_address_ = isa::Address{kCodeAddress};
        special.return_address_ = isa::Address{kCodeAddress + 0x40U};
        special.performance_counter_ = 0U;

        // Configure stack values so Grow/Fall can be checked deterministically.
        special.stack_.current = isa::Address{0x10001000U};
        special.stack_.base = isa::Address{0x10001000U};
        special.stack_.limit = isa::Address{0x10002000U};

        ASSERT_TRUE(cpu.Poke(kMemoryBase + offsetof(isa::VectorTable, reset_handler), kCodeAddress));
        ASSERT_TRUE(
            cpu.Poke(kMemoryBase + offsetof(isa::VectorTable, instruction_fault_handler), kInstructionFaultHandler));
        ASSERT_TRUE(cpu.Poke(kMemoryBase + offsetof(isa::VectorTable, trip_handler), kTripHandler));
        ASSERT_TRUE(cpu.Poke(kMemoryBase + offsetof(isa::VectorTable, system_call_handler), kSystemCallHandler));
        ASSERT_TRUE(cpu.Poke(kMemoryBase + offsetof(isa::VectorTable, privilege_handler), kPrivilegeHandler));
        ASSERT_TRUE(cpu.Poke(kMemoryBase + offsetof(isa::VectorTable, safe_handler), kSafeHandler));

        cpu.GetScratch()[0].as_u32[0] = 0U;
        cpu.GetScratch()[1].as_u32[0] = 0U;
        cpu.GetScratch()[2].as_u32[0] = 7U;
        cpu.GetScratch()[3].as_u32[0] = 3U;
        cpu.GetScratch()[4].as_u32[0] = 0xF0U;
        cpu.GetScratch()[5].as_u32[0] = 0x0FU;

        cpu.GetEvaluations()[0].value = 0U;
        cpu.GetEvaluations()[1].value = 0U;
    }

    void RunSingleInstruction(isa::instructions::Instruction const& instruction) {
        const uint32_t pc = cpu.ViewSpecial().program_address_.value;
        ASSERT_TRUE(cpu.Poke(pc, instruction.raw));
        cpu.Cycle();
    }
};

TEST_F(InstructionTest, NoOpAdvancesProgramCounter) {
    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::NoOp{}});

    EXPECT_EQ(kCodeAddress + 4U, cpu.ViewSpecial().program_address_.value);
    EXPECT_EQ(1U, cpu.ViewSpecial().performance_counter_);
}

TEST_F(InstructionTest, PrivilegedInstructionInNonprivilegedModeRaisesPrivilegeFault) {
    ASSERT_TRUE(cpu.ViewSpecial().mode_.nonprivileged);
    ASSERT_FALSE(cpu.ViewSpecial().mode_.privileged);
    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Halt{}});

    EXPECT_FALSE(cpu.IsHalted());
    EXPECT_EQ(kPrivilegeHandler, cpu.ViewSpecial().program_address_.value);
    EXPECT_TRUE(cpu.ViewSpecial().exception_.privilege_fault);
}

TEST_F(InstructionTest, TripInNonprivilegedModeRaisesPrivilegeFault) {
    ASSERT_TRUE(cpu.ViewSpecial().mode_.nonprivileged);
    ASSERT_FALSE(cpu.ViewSpecial().mode_.privileged);
    RunSingleInstruction(isa::instructions::Instruction{
        isa::instructions::Trip{isa::Immediate<10>{static_cast<uint32_t>(isa::ExceptionType::Tripped)}}});

    EXPECT_FALSE(cpu.ViewSpecial().exception_.tripped);
    EXPECT_EQ(kPrivilegeHandler, cpu.ViewSpecial().program_address_.value);
    EXPECT_TRUE(cpu.ViewSpecial().exception_.privilege_fault);
}

TEST_F(InstructionTest, TickerInterruptRoutesToTickerHandler) {
    constexpr uint32_t kTickerHandler = 0x10000240U;
    ASSERT_TRUE(cpu.Poke(kMemoryBase + offsetof(isa::VectorTable, ticker_handler), kTickerHandler));
    cpu.TriggerTicker();
    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::NoOp{}});

    EXPECT_EQ(kTickerHandler, cpu.ViewSpecial().program_address_.value);
    EXPECT_TRUE(cpu.ViewSpecial().exception_.ticker);
}

TEST_F(InstructionTest, UnmaskableInterruptRoutesToUnmaskableHandler) {
    constexpr uint32_t kUnmaskableHandler = 0x10000250U;
    ASSERT_TRUE(cpu.Poke(kMemoryBase + offsetof(isa::VectorTable, unmaskable_handler), kUnmaskableHandler));
    cpu.TriggerUnmaskable();
    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::NoOp{}});

    EXPECT_EQ(kUnmaskableHandler, cpu.ViewSpecial().program_address_.value);
    EXPECT_TRUE(cpu.ViewSpecial().exception_.unmaskable);
}

TEST_F(InstructionTest, MaskedTickerInterruptIsDropped) {
    cpu.GetSpecial().exception_mask_.ticker = 0;
    cpu.TriggerTicker();
    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::NoOp{}});

    EXPECT_EQ(kCodeAddress + 4U, cpu.ViewSpecial().program_address_.value);
    EXPECT_FALSE(cpu.ViewSpecial().exception_.ticker);
}

TEST_F(InstructionTest, NestedExceptionRoutesToNestedHandler) {
    constexpr uint32_t kNestedHandler = 0x10000248U;
    ASSERT_TRUE(cpu.Poke(kMemoryBase + offsetof(isa::VectorTable, nested_handler), kNestedHandler));
    cpu.GetSpecial().mode_.exception = 1;
    cpu.GetSpecial().mode_.privileged = 1;
    cpu.GetSpecial().mode_.nonprivileged = 0;
    cpu.GetSpecial().exception_.bus_fault = 1;

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::NoOp{}});

    EXPECT_TRUE(cpu.ViewSpecial().exception_.nested);
    EXPECT_EQ(kNestedHandler, cpu.ViewSpecial().program_address_.value);
}

TEST_F(InstructionTest, DeferredInterruptFiresAfterNextInstruction) {
    constexpr uint32_t kDeferredHandler = 0x10000260U;
    ASSERT_TRUE(cpu.Poke(kMemoryBase + offsetof(isa::VectorTable, deferred_handler), kDeferredHandler));
    cpu.TriggerDeferred();
    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::NoOp{}});

    EXPECT_EQ(kCodeAddress + 4U, cpu.ViewSpecial().program_address_.value);
    EXPECT_FALSE(cpu.ViewSpecial().exception_.deferred);

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::NoOp{}});

    EXPECT_EQ(kDeferredHandler, cpu.ViewSpecial().program_address_.value);
    EXPECT_TRUE(cpu.ViewSpecial().exception_.deferred);
}

TEST_F(InstructionTest, ExternalInterruptRoutesToExternalHandlerTable) {
    constexpr uint32_t kExternalHandler = 0x10000270U;
    constexpr uint32_t kExternalTable = 0x10000300U;
    ASSERT_TRUE(cpu.Poke(kMemoryBase + offsetof(isa::VectorTable, external_handler_table), kExternalTable));
    ASSERT_TRUE(cpu.Poke(kExternalTable, kExternalHandler));

    cpu.GetSpecial().external_mask_ = 0xFFFFFFFFU;
    cpu.TriggerExternal(0U);
    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::NoOp{}});

    EXPECT_EQ(kExternalHandler, cpu.ViewSpecial().program_address_.value);
    EXPECT_TRUE(cpu.ViewSpecial().exception_.external);
    EXPECT_EQ(0U, cpu.ViewSpecial().external_pending_);
    EXPECT_EQ(0U, cpu.ViewSpecial().external_source_);
}

TEST_F(InstructionTest, HaltSetsHaltedState) {
    cpu.GetSpecial().mode_.privileged = 1;
    cpu.GetSpecial().mode_.nonprivileged = 0;
    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Halt{}});

    EXPECT_TRUE(cpu.IsHalted());
    EXPECT_EQ(kCodeAddress + 4U, cpu.ViewSpecial().program_address_.value);
}

TEST_F(InstructionTest, CopyCopiesValueWithoutClearingSource) {
    cpu.GetScratch()[1].as_u32[0] = 0x11111111U;
    cpu.GetScratch()[2].as_u32[0] = 0x22222222U;

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Copy{
        isa::Operand{isa::Operand::Type::Scratch, 1}, isa::Operand{isa::Operand::Type::Scratch, 2}}});

    EXPECT_EQ(0x22222222U, cpu.ViewScratch()[1].as_u32[0]);
    EXPECT_EQ(0x22222222U, cpu.ViewScratch()[2].as_u32[0]);
    EXPECT_FALSE(cpu.ViewSpecial().exception_.instruction_fault);
    EXPECT_EQ(kCodeAddress + 4U, cpu.ViewSpecial().program_address_.value);
}

TEST_F(InstructionTest, MoveCopiesScratchRegisterAndClearsSource) {
    cpu.GetScratch()[2].as_u32[0] = 0x12345678U;

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Move{
        isa::Operand{isa::Operand::Type::Scratch, 1}, isa::Operand{isa::Operand::Type::Scratch, 2}}});

    EXPECT_EQ(0x12345678U, cpu.ViewScratch()[1].as_u32[0]);
    EXPECT_EQ(0U, cpu.ViewScratch()[2].as_u32[0]);
}

TEST_F(InstructionTest, MoveImmediateToScratchWritesDestination) {
    RunSingleInstruction(isa::instructions::Instruction{
        isa::instructions::MoveImmediate{isa::Operand{isa::Operand::Type::Scratch, 1}, isa::Immediate<16>{0xABCDU}}});

    EXPECT_EQ(0xABCDU, cpu.ViewScratch()[1].as_u32[0]);
}

TEST_F(InstructionTest, MoveImmediateToScratchWritesDestination2) {
    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::MoveImmediate{
        isa::Operand{isa::Operand::Type::Scratch, 1}, isa::Immediate<16>{0xABCDU}, true}});

    EXPECT_EQ(0xABCD0000U, cpu.ViewScratch()[1].as_u32[0]);
}

TEST_F(InstructionTest, MoveImmediateToScratchWritesDestination3) {
    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::MoveImmediate{
        isa::Operand{isa::Operand::Type::Scratch, 1}, isa::Immediate<16>{0xABCDU}, true}});
    RunSingleInstruction(isa::instructions::Instruction{
        isa::instructions::MoveImmediate{isa::Operand{isa::Operand::Type::Scratch, 1}, isa::Immediate<16>{0xEF89U}}});

    EXPECT_EQ(0xABCDEF89U, cpu.ViewScratch()[1].as_u32[0]);
}

TEST_F(InstructionTest, MoveImmediateToEvaluationWritesLowByte) {
    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::MoveImmediate{
        isa::Operand{isa::Operand::Type::Evaluation, 1}, isa::instructions::MoveImmediate::ImmediateType{0xA5U}}});

    EXPECT_EQ(0xA5U, cpu.ViewEvaluations()[1].value);
}

TEST_F(InstructionTest, ErasedWordIsNoOp) {
    isa::instructions::Instruction erased;
    erased.raw = 0xFFFFFFFFU;
    EXPECT_EQ(isa::Operator::None, erased.base());

    const auto program_address = cpu.ViewSpecial().program_address_.value;
    RunSingleInstruction(erased);
    EXPECT_EQ(program_address + sizeof(isa::instructions::Instruction), cpu.ViewSpecial().program_address_.value);
}

TEST_F(InstructionTest, SwapExchangesScratchWithMemory) {
    ASSERT_TRUE(cpu.Poke(kDataAddress, 0x55555555U));
    cpu.GetScratch()[1].as_u32[0] = 0xAAAAAAAAU;
    cpu.GetScratch()[2].as_address = isa::Address{kDataAddress};

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Swap{
        isa::Operand{isa::Operand::Type::Scratch, 1}, isa::Operand{isa::Operand::Type::Scratch, 2}}});

    uint32_t word = 0U;
    ASSERT_TRUE(cpu.Peek(kDataAddress, word));
    EXPECT_EQ(0xAAAAAAAAU, word);
    EXPECT_EQ(0x55555555U, cpu.ViewScratch()[1].as_u32[0]);
}

TEST_F(InstructionTest, SwapToInvalidAddressRaisesBusFault) {
    cpu.GetScratch()[1].as_u32[0] = 0x1234U;
    cpu.GetScratch()[2].as_address = isa::Address{0xF0000000U};

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Swap{
        isa::Operand{isa::Operand::Type::Scratch, 1}, isa::Operand{isa::Operand::Type::Scratch, 2}}});

    EXPECT_EQ(0x1234U, cpu.ViewScratch()[1].as_u32[0]);
}

TEST_F(InstructionTest, ZeroClearsMaskedScratchRegisters) {
    cpu.GetScratch()[0].as_u32[0] = 10U;
    cpu.GetScratch()[1].as_u32[0] = 11U;
    cpu.GetScratch()[2].as_u32[0] = 12U;

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Zero{
        isa::Operand{isa::Operand::Type::Mask, isa::Immediate<16>{0b0111U}}, isa::RegisterType::Scratch}});

    EXPECT_EQ(0U, cpu.ViewScratch()[0].as_u32[0]);
    EXPECT_EQ(0U, cpu.ViewScratch()[1].as_u32[0]);
    EXPECT_EQ(0U, cpu.ViewScratch()[2].as_u32[0]);
}

TEST_F(InstructionTest, LoadReadsMemoryIntoScratch) {
    ASSERT_TRUE(cpu.Poke(kDataAddress, 0xCAFEBABEU));
    cpu.GetScratch()[1].as_address = isa::Address{kDataAddress};

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Load::Word(
        isa::Operand{isa::Operand::Type::Scratch, 2}, isa::Operand{isa::Operand::Type::Scratch, 1})});

    EXPECT_EQ(0xCAFEBABEU, cpu.ViewScratch()[2].as_u32[0]);
}

TEST_F(InstructionTest, SaveWritesScratchToMemory) {
    cpu.GetScratch()[1].as_address = isa::Address{kDataAddress};
    cpu.GetScratch()[2].as_u32[0] = 0xDEADBEEFU;

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Save::Word(
        isa::Operand{isa::Operand::Type::Scratch, 2}, isa::Operand{isa::Operand::Type::Scratch, 1})});

    uint32_t saved = 0U;
    ASSERT_TRUE(cpu.Peek(kDataAddress, saved));
    EXPECT_EQ(0xDEADBEEFU, saved);
}

TEST_F(InstructionTest, LoadByteReadsSelectedByteLane) {
    ASSERT_TRUE(cpu.Poke(kDataAddress, 0xAABBCCDDU));
    cpu.GetScratch()[1].as_address = isa::Address{kDataAddress};

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Load::Byte(
        isa::Operand{isa::Operand::Type::Scratch, 2}, isa::Operand{isa::Operand::Type::Scratch, 1}, 2U)});

    EXPECT_EQ(0xBBU, cpu.ViewScratch()[2].as_u32[0]);
}

TEST_F(InstructionTest, LoadHalfWordReadsSelectedHalfWordLane) {
    ASSERT_TRUE(cpu.Poke(kDataAddress, 0xAABBCCDDU));
    cpu.GetScratch()[1].as_address = isa::Address{kDataAddress};

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Load::HalfWord(
        isa::Operand{isa::Operand::Type::Scratch, 2}, isa::Operand{isa::Operand::Type::Scratch, 1}, 1U)});

    EXPECT_EQ(0xAABBU, cpu.ViewScratch()[2].as_u32[0]);
}

TEST_F(InstructionTest, LoadWordIncrementUpdatesBaseRegister) {
    ASSERT_TRUE(cpu.Poke(kDataAddress, 0x11223344U));
    cpu.GetScratch()[1].as_address = isa::Address{kDataAddress};

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Load::Word(
        isa::Operand{isa::Operand::Type::Scratch, 2}, isa::Operand{isa::Operand::Type::Scratch, 1},
        isa::instructions::Load::ImmediateType{4U}, true)});

    EXPECT_EQ(0x11223344U, cpu.ViewScratch()[2].as_u32[0]);
    EXPECT_EQ(kDataAddress + 4U, cpu.ViewScratch()[1].as_address.value);
}

TEST_F(InstructionTest, SaveByteWritesSelectedByteLane) {
    ASSERT_TRUE(cpu.Poke(kDataAddress, 0x11223344U));
    cpu.GetScratch()[1].as_address = isa::Address{kDataAddress};
    cpu.GetScratch()[2].as_u32[0] = 0xAAU;

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Save::Byte(
        isa::Operand{isa::Operand::Type::Scratch, 2}, isa::Operand{isa::Operand::Type::Scratch, 1}, 2U)});

    uint32_t saved = 0U;
    ASSERT_TRUE(cpu.Peek(kDataAddress, saved));
    EXPECT_EQ(0x11AA3344U, saved);
}

TEST_F(InstructionTest, SaveHalfWordWritesSelectedHalfWordLane) {
    ASSERT_TRUE(cpu.Poke(kDataAddress, 0x11223344U));
    cpu.GetScratch()[1].as_address = isa::Address{kDataAddress};
    cpu.GetScratch()[2].as_u32[0] = 0xBEEFU;

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Save::HalfWord(
        isa::Operand{isa::Operand::Type::Scratch, 2}, isa::Operand{isa::Operand::Type::Scratch, 1}, 1U)});

    uint32_t saved = 0U;
    ASSERT_TRUE(cpu.Peek(kDataAddress, saved));
    EXPECT_EQ(0xBEEF3344U, saved);
}

TEST_F(InstructionTest, SaveWordOffsetWritesAtBasePlusImmediateWithoutIncrementingBase) {
    ASSERT_TRUE(cpu.Poke(kDataAddress, 0x11223344U));
    ASSERT_TRUE(cpu.Poke(kDataAddress + 4U, 0x55667788U));
    cpu.GetScratch()[1].as_address = isa::Address{kDataAddress};
    cpu.GetScratch()[2].as_u32[0] = 0xDEADBEEFU;

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Save::Word(
        isa::Operand{isa::Operand::Type::Scratch, 2}, isa::Operand{isa::Operand::Type::Scratch, 1},
        isa::instructions::Save::ImmediateType{4U}, false)});

    uint32_t saved_base = 0U;
    uint32_t saved_offset = 0U;
    ASSERT_TRUE(cpu.Peek(kDataAddress, saved_base));
    ASSERT_TRUE(cpu.Peek(kDataAddress + 4U, saved_offset));
    EXPECT_EQ(0x11223344U, saved_base);
    EXPECT_EQ(0xDEADBEEFU, saved_offset);
    EXPECT_EQ(kDataAddress, cpu.ViewScratch()[1].as_address.value);
}

TEST_F(InstructionTest, LoadFromStackReadsWordAtStackCurrentAddress) {
    cpu.GetSpecial().stack_.current = isa::Address{kDataAddress};
    ASSERT_TRUE(cpu.Poke(kDataAddress, 0xCAFED00DU));

    RunSingleInstruction(isa::instructions::Instruction{
        isa::instructions::Load::FromStack(isa::Operand{isa::Operand::Type::Scratch, 2})});

    EXPECT_EQ(0xCAFED00DU, cpu.ViewScratch()[2].as_u32[0]);
    EXPECT_FALSE(cpu.ViewSpecial().exception_.bus_fault);
    EXPECT_FALSE(cpu.ViewSpecial().exception_.instruction_fault);
}

TEST_F(InstructionTest, SaveToStackWritesWordAtStackCurrentAddress) {
    cpu.GetSpecial().stack_.current = isa::Address{kDataAddress};
    cpu.GetScratch()[2].as_u32[0] = 0xDEADC0DEU;

    RunSingleInstruction(
        isa::instructions::Instruction{isa::instructions::Save::ToStack(isa::Operand{isa::Operand::Type::Scratch, 2})});

    uint32_t saved = 0U;
    ASSERT_TRUE(cpu.Peek(kDataAddress, saved));
    EXPECT_EQ(0xDEADC0DEU, saved);
    EXPECT_FALSE(cpu.ViewSpecial().exception_.bus_fault);
    EXPECT_FALSE(cpu.ViewSpecial().exception_.instruction_fault);
}

TEST_F(InstructionTest, LoadFromProgramAddressReadsCurrentInstructionWord) {
    const isa::instructions::Instruction load_from_pa{
        isa::instructions::Load::FromProgramAddress(isa::Operand{isa::Operand::Type::Scratch, 2})};

    RunSingleInstruction(load_from_pa);

    EXPECT_EQ(load_from_pa.raw, cpu.ViewScratch()[2].as_u32[0]);
    EXPECT_FALSE(cpu.ViewSpecial().exception_.bus_fault);
    EXPECT_FALSE(cpu.ViewSpecial().exception_.instruction_fault);
}

TEST_F(InstructionTest, SaveToProgramAddressOverwritesCurrentInstructionWord) {
    cpu.GetScratch()[2].as_u32[0] = 0xA5A5F00DU;
    const isa::instructions::Instruction save_to_pa{
        isa::instructions::Save::ToProgramAddress(isa::Operand{isa::Operand::Type::Scratch, 2})};

    RunSingleInstruction(save_to_pa);

    uint32_t saved = 0U;
    ASSERT_TRUE(cpu.Peek(kCodeAddress, saved));
    EXPECT_EQ(0xA5A5F00DU, saved);
    EXPECT_FALSE(cpu.ViewSpecial().exception_.bus_fault);
    EXPECT_FALSE(cpu.ViewSpecial().exception_.instruction_fault);
}

TEST_F(InstructionTest, LeapJumpsToTargetAddress) {
    cpu.GetScratch()[1].as_address = isa::Address{0x10000180U};

    RunSingleInstruction(isa::instructions::Instruction{
        isa::instructions::Leap{isa::Operand{isa::Operand::Type::Scratch, 1}, isa::SignedImmediate<10>{0}}});

    // The register holds the address to run next, so that is where the program address ends up: it is not advanced
    // past it as it would be for a fall-through instruction.
    EXPECT_EQ(0x10000180U, cpu.ViewSpecial().program_address_.value);
}

TEST_F(InstructionTest, LeapImmediateIsMeasuredInInstructions) {
    // The immediate counts instructions rather than bytes, so two instructions ahead of the base is eight bytes on.
    cpu.GetScratch()[1].as_address = isa::Address{0x10000180U};

    RunSingleInstruction(isa::instructions::Instruction{
        isa::instructions::Leap{isa::Operand{isa::Operand::Type::Scratch, 1}, isa::SignedImmediate<10>{2}}});

    EXPECT_EQ(0x10000188U, cpu.ViewSpecial().program_address_.value);
}

TEST_F(InstructionTest, LeapBackwardsScalesTheImmediateAndLandsOnTheTarget) {
    cpu.GetScratch()[1].as_address = isa::Address{0x10000180U};

    RunSingleInstruction(isa::instructions::Instruction{
        isa::instructions::Leap{isa::Operand{isa::Operand::Type::Scratch, 1}, isa::SignedImmediate<10>{-2}}});

    EXPECT_EQ(0x10000178U, cpu.ViewSpecial().program_address_.value);
}

TEST_F(InstructionTest, LeapThatIsNotTakenFallsThrough) {
    // The mask has a bit the evaluation does not, so the leap does not happen and the program address advances by the
    // size of an instruction as it does for any other instruction.
    cpu.GetEvaluations()[0].value = 0x00U;
    cpu.GetEvaluations()[1].value = 0x20U;
    cpu.GetScratch()[1].as_address = isa::Address{0x10000180U};

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Leap{
        isa::Operand{isa::Operand::Type::Evaluation, 0}, isa::Operand{isa::Operand::Type::Evaluation, 1},
        isa::Operand{isa::Operand::Type::Scratch, 1}, isa::SignedImmediate<10>{0}}});

    EXPECT_EQ(kCodeAddress + 4U, cpu.ViewSpecial().program_address_.value);
}

TEST_F(InstructionTest, LeapBeyondMaximumAddressRaisesBusFault) {
    cpu.GetScratch()[1].as_address = isa::Address{std::numeric_limits<isa::Address::StorageType>::max()};

    RunSingleInstruction(isa::instructions::Instruction{
        isa::instructions::Leap{isa::Operand{isa::Operand::Type::Scratch, 1}, isa::SignedImmediate<10>{2}}});

    EXPECT_TRUE(cpu.ViewSpecial().exception_.bus_fault);
    EXPECT_NE(0x00000001U, cpu.ViewSpecial().program_address_.value);
}

TEST_F(InstructionTest, LeapBelowZeroUnderflowRaisesBusFault) {
    cpu.GetScratch()[1].as_address = isa::Address{0U};

    RunSingleInstruction(isa::instructions::Instruction{
        isa::instructions::Leap{isa::Operand{isa::Operand::Type::Scratch, 1}, isa::SignedImmediate<10>{-2}}});

    EXPECT_TRUE(cpu.ViewSpecial().exception_.bus_fault);
    EXPECT_NE(0xFFFFFFFEU, cpu.ViewSpecial().program_address_.value);
}

TEST_F(InstructionTest, UnreadableVectorTableThrowsDuringHandlerLookup) {
    // Point the vector table into the flash bus range where no memory is attached, so every handler
    // lookup (including the reset vector) fails and GetHandler must surface the invalid state.
    cpu.GetSpecial().vector_table_address_ = isa::Address{0x00100000U};
    cpu.GetSpecial().exception_.bus_fault = 1;

    EXPECT_THROW(cpu.Cycle(), std::runtime_error);
}

TEST_F(InstructionTest, StandardInstructionEncodingsReserveBottomTwoBits) {
    const isa::instructions::Instruction instr{isa::instructions::Move{isa::Operand{isa::Operand::Type::Scratch, 1},
                                                                       isa::Operand{isa::Operand::Type::Scratch, 2}}};
    EXPECT_EQ(0U, instr.raw & 0x3U);
}

TEST_F(InstructionTest, ImmediateLeapJumpsToAbsoluteAddress) {
    RunSingleInstruction(
        isa::instructions::Instruction{isa::instructions::LeapImmediate{isa::Address{0x10000180U}, false}});

    EXPECT_EQ(0x10000180U, cpu.ViewSpecial().program_address_.value);
    EXPECT_EQ(kCodeAddress + 0x40U, cpu.ViewSpecial().return_address_.value);
}

TEST_F(InstructionTest, ImmediateLeapWithSaveStoresReturnAddress) {
    RunSingleInstruction(
        isa::instructions::Instruction{isa::instructions::LeapImmediate{isa::Address{0x100001C0U}, true}});

    EXPECT_EQ(kCodeAddress + 4U, cpu.ViewSpecial().return_address_.value);
    EXPECT_EQ(0x100001C0U, cpu.ViewSpecial().program_address_.value);
}

TEST_F(InstructionTest, BackJumpsToReturnAddress) {
    cpu.GetSpecial().return_address_ = isa::Address{0x100001C0U};

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Back{false}});

    EXPECT_EQ(0x100001C0U, cpu.ViewSpecial().program_address_.value);
    EXPECT_EQ(0x100001C0U, cpu.ViewSpecial().return_address_.value);
}

TEST_F(InstructionTest, BackWithZeroSetsReturnAddressToSafeHandler) {
    cpu.GetSpecial().return_address_ = isa::Address{0x100001C0U};

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Back{true}});

    EXPECT_EQ(0x100001C0U, cpu.ViewSpecial().program_address_.value);
    EXPECT_EQ(kSafeHandler, cpu.ViewSpecial().return_address_.value);
}

TEST_F(InstructionTest, SafeExceptionRoutesToSafeHandlerAboveExternalPriority) {
    cpu.GetSpecial().exception_.safe = 1;
    cpu.GetSpecial().exception_.external = 1;
    cpu.GetSpecial().numeral_.trip = isa::to_underlying(isa::ExceptionType::Safe);

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::NoOp{}});

    EXPECT_EQ(kSafeHandler, cpu.ViewSpecial().program_address_.value);
}

TEST_F(InstructionTest, PrivilegeExceptionRoutesAboveSafeAndExternalPriority) {
    cpu.GetSpecial().exception_.privilege_fault = 1;
    cpu.GetSpecial().exception_.safe = 1;
    cpu.GetSpecial().exception_.external = 1;
    cpu.GetSpecial().numeral_.trip = isa::to_underlying(isa::ExceptionType::Privilege);

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::NoOp{}});

    EXPECT_EQ(kPrivilegeHandler, cpu.ViewSpecial().program_address_.value);
}

TEST_F(InstructionTest, GrowMovesStackPointerDownByImmediateWords) {
    auto& stack = cpu.GetSpecial().stack_;
    stack.base = isa::Address{0x10000000U};
    stack.current = isa::Address{0x10001000U};
    stack.limit = isa::Address{0x10002000U};

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Grow{isa::Immediate<10>{1U}}});

    EXPECT_EQ(0x10000FFCU, cpu.ViewSpecial().stack_.current.value);
    EXPECT_FALSE(cpu.ViewSpecial().exception_.stack_fault);
}

TEST_F(InstructionTest, GrowCanReachStackBase) {
    auto& stack = cpu.GetSpecial().stack_;
    stack.base = isa::Address{0x10000000U};
    stack.current = isa::Address{0x10000004U};
    stack.limit = isa::Address{0x10002000U};

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Grow{isa::Immediate<10>{1U}}});

    EXPECT_EQ(0x10000000U, cpu.ViewSpecial().stack_.current.value);
    EXPECT_FALSE(cpu.ViewSpecial().exception_.stack_fault);
}

TEST_F(InstructionTest, GrowSetsStackFaultWhenGrowingBelowBase) {
    auto& stack = cpu.GetSpecial().stack_;
    stack.base = isa::Address{0x10000000U};
    stack.current = isa::Address{0x10000004U};
    stack.limit = isa::Address{0x10002000U};

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Grow{isa::Immediate<10>{2U}}});

    EXPECT_TRUE(cpu.ViewSpecial().exception_.stack_fault);
    EXPECT_EQ(0x10000004U, cpu.ViewSpecial().stack_.current.value);
}

TEST_F(InstructionTest, GrowSetsStackFaultWhenThePointerWouldWrap) {
    auto& stack = cpu.GetSpecial().stack_;
    stack.base = isa::Address{0x00000000U};
    stack.current = isa::Address{0x00000002U};
    stack.limit = isa::Address{0x00001000U};

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Grow{isa::Immediate<10>{1U}}});

    EXPECT_TRUE(cpu.ViewSpecial().exception_.stack_fault);
    EXPECT_EQ(0x00000002U, cpu.ViewSpecial().stack_.current.value);
}

TEST_F(InstructionTest, GrowByZeroDoesNotMoveOrFault) {
    auto& stack = cpu.GetSpecial().stack_;
    stack.base = isa::Address{0x10000000U};
    stack.current = isa::Address{0x10002000U};
    stack.limit = isa::Address{0x10002000U};

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Grow{isa::Immediate<10>{0U}}});

    EXPECT_EQ(0x10002000U, cpu.ViewSpecial().stack_.current.value);
    EXPECT_FALSE(cpu.ViewSpecial().exception_.stack_fault);
}

TEST_F(InstructionTest, FallMovesStackPointerUpByImmediateWords) {
    cpu.GetSpecial().stack_.current = isa::Address{0x10000FFCU};

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Fall{isa::Immediate<10>{1U}}});

    EXPECT_EQ(0x10001000U, cpu.ViewSpecial().stack_.current.value);
}

TEST_F(InstructionTest, FallSetsStackFaultWhenRestoringAboveLimit) {
    auto& stack = cpu.GetSpecial().stack_;
    stack.base = isa::Address{0x10000000U};
    stack.current = isa::Address{0x10001FFCU};
    stack.limit = isa::Address{0x10002000U};

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Fall{isa::Immediate<10>{2U}}});

    EXPECT_TRUE(cpu.ViewSpecial().exception_.stack_fault);
    EXPECT_EQ(0x10001FFCU, cpu.ViewSpecial().stack_.current.value);
}

TEST_F(InstructionTest, FallByZeroAtEmptyStackIsNoOp) {
    auto& stack = cpu.GetSpecial().stack_;
    stack.base = isa::Address{0x10000000U};
    stack.current = isa::Address{0x10002000U};
    stack.limit = isa::Address{0x10002000U};

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Fall{isa::Immediate<10>{0U}}});

    EXPECT_EQ(0x10002000U, cpu.ViewSpecial().stack_.current.value);
    EXPECT_FALSE(cpu.ViewSpecial().exception_.stack_fault);
}

TEST_F(InstructionTest, GrowThenFallRoundTripsStackPointer) {
    auto& stack = cpu.GetSpecial().stack_;
    stack.base = isa::Address{0x10000000U};
    stack.current = isa::Address{0x10001000U};
    stack.limit = isa::Address{0x10002000U};

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Grow{isa::Immediate<10>{3U}}});
    EXPECT_EQ(0x10000FF4U, cpu.ViewSpecial().stack_.current.value);

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Fall{isa::Immediate<10>{3U}}});

    EXPECT_EQ(0x10001000U, cpu.ViewSpecial().stack_.current.value);
    EXPECT_FALSE(cpu.ViewSpecial().exception_.stack_fault);
}

TEST_F(InstructionTest, FallThenGrowRoundTripsStackPointer) {
    auto& stack = cpu.GetSpecial().stack_;
    stack.base = isa::Address{0x10000000U};
    stack.current = isa::Address{0x10001000U};
    stack.limit = isa::Address{0x10002000U};

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Fall{isa::Immediate<10>{2U}}});
    EXPECT_EQ(0x10001008U, cpu.ViewSpecial().stack_.current.value);

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Grow{isa::Immediate<10>{2U}}});

    EXPECT_EQ(0x10001000U, cpu.ViewSpecial().stack_.current.value);
    EXPECT_FALSE(cpu.ViewSpecial().exception_.stack_fault);
}

TEST_F(InstructionTest, GrowToBaseThenFallReturnsToLimit) {
    // The empty-stack pointer is the exclusive limit and the base is inclusive, so a full grow followed by an equal
    // fall must traverse both endpoints without faulting.
    auto& stack = cpu.GetSpecial().stack_;
    stack.base = isa::Address{0x10001000U};
    stack.current = isa::Address{0x10001010U};
    stack.limit = isa::Address{0x10001010U};

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Grow{isa::Immediate<10>{4U}}});
    EXPECT_EQ(0x10001000U, cpu.ViewSpecial().stack_.current.value);
    EXPECT_FALSE(cpu.ViewSpecial().exception_.stack_fault);

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Fall{isa::Immediate<10>{4U}}});

    EXPECT_EQ(0x10001010U, cpu.ViewSpecial().stack_.current.value);
    EXPECT_FALSE(cpu.ViewSpecial().exception_.stack_fault);
}

TEST_F(InstructionTest, GrowThenFallKeepsTrackOfMixedImmediates) {
    auto& stack = cpu.GetSpecial().stack_;
    stack.base = isa::Address{0x10000000U};
    stack.current = isa::Address{0x10001000U};
    stack.limit = isa::Address{0x10002000U};

    // The fall displacements do not mirror the grow displacements; both sequences total 31 words, so only a running
    // pointer that accumulates each step lands back on the starting address.
    constexpr std::array<uint32_t, 4> grow_steps{4U, 8U, 16U, 3U};
    constexpr std::array<uint32_t, 4> grow_expected{0x10000FF0U, 0x10000FD0U, 0x10000F90U, 0x10000F84U};
    for (size_t i = 0; i < grow_steps.size(); ++i) {
        RunSingleInstruction(
            isa::instructions::Instruction{isa::instructions::Grow{isa::Immediate<10>{grow_steps[i]}}});
        EXPECT_EQ(grow_expected[i], cpu.ViewSpecial().stack_.current.value) << "grow step " << i;
        EXPECT_FALSE(cpu.ViewSpecial().exception_.stack_fault) << "grow step " << i;
    }

    constexpr std::array<uint32_t, 5> fall_steps{8U, 3U, 12U, 4U, 4U};
    constexpr std::array<uint32_t, 5> fall_expected{0x10000FA4U, 0x10000FB0U, 0x10000FE0U, 0x10000FF0U, 0x10001000U};
    for (size_t i = 0; i < fall_steps.size(); ++i) {
        RunSingleInstruction(
            isa::instructions::Instruction{isa::instructions::Fall{isa::Immediate<10>{fall_steps[i]}}});
        EXPECT_EQ(fall_expected[i], cpu.ViewSpecial().stack_.current.value) << "fall step " << i;
        EXPECT_FALSE(cpu.ViewSpecial().exception_.stack_fault) << "fall step " << i;
    }
}

TEST_F(InstructionTest, FallReachesLimitExactlyButCannotPassIt) {
    auto& stack = cpu.GetSpecial().stack_;
    stack.base = isa::Address{0x10000000U};
    stack.current = isa::Address{0x10001FFCU};
    stack.limit = isa::Address{0x10002000U};

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Fall{isa::Immediate<10>{1U}}});
    EXPECT_EQ(0x10002000U, cpu.ViewSpecial().stack_.current.value);
    EXPECT_FALSE(cpu.ViewSpecial().exception_.stack_fault);

    // There is no storage above `limit`, so one more word must fault and leave the pointer alone.
    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Fall{isa::Immediate<10>{1U}}});
    EXPECT_EQ(0x10002000U, cpu.ViewSpecial().stack_.current.value);
    EXPECT_TRUE(cpu.ViewSpecial().exception_.stack_fault);
}

TEST_F(InstructionTest, PushStoresSelectedRegistersAndMovesStackPointer) {
    auto& stack = cpu.GetSpecial().stack_;
    stack.base = isa::Address{0x10000000U};
    stack.current = isa::Address{0x10001000U};
    stack.limit = isa::Address{0x10002000U};

    cpu.GetScratch()[0].as_u32[0] = 0xAAAABBBBU;
    cpu.GetScratch()[3].as_u32[0] = 0xCCCCDDDDU;

    RunSingleInstruction(isa::instructions::Instruction{
        isa::instructions::Push{isa::instructions::Push::ImmediateType{0b0000'0000'0000'1001U}}});

    EXPECT_EQ(0x10000FF8U, cpu.ViewSpecial().stack_.current.value);

    uint32_t first = 0U;
    uint32_t second = 0U;
    ASSERT_TRUE(cpu.Peek(isa::Address{0x10000FF8U}, first));
    ASSERT_TRUE(cpu.Peek(isa::Address{0x10000FFCU}, second));
    EXPECT_EQ(0xAAAABBBBU, first);
    EXPECT_EQ(0xCCCCDDDDU, second);
    EXPECT_FALSE(cpu.ViewSpecial().exception_.stack_fault);
    EXPECT_FALSE(cpu.ViewSpecial().exception_.bus_fault);
}

TEST_F(InstructionTest, PushThenPullRoundTripsSelectedRegisters) {
    auto& stack = cpu.GetSpecial().stack_;
    stack.base = isa::Address{0x10000000U};
    stack.current = isa::Address{0x10001000U};
    stack.limit = isa::Address{0x10002000U};

    cpu.GetScratch()[0].as_u32[0] = 0xAAAA0000U;
    cpu.GetScratch()[2].as_u32[0] = 0xCCCC0000U;
    cpu.GetScratch()[5].as_u32[0] = 0x55550000U;

    // s0, s2 and s5
    constexpr uint32_t mask = 0b0000'0000'0010'0101U;
    RunSingleInstruction(
        isa::instructions::Instruction{isa::instructions::Push{isa::instructions::Push::ImmediateType{mask}}});

    EXPECT_EQ(0x10000FF4U, cpu.ViewSpecial().stack_.current.value);
    EXPECT_FALSE(cpu.ViewSpecial().exception_.stack_fault);

    // Clobber the registers so the pull has to restore them from memory.
    cpu.GetScratch()[0].as_u32[0] = 0U;
    cpu.GetScratch()[2].as_u32[0] = 0U;
    cpu.GetScratch()[5].as_u32[0] = 0U;

    RunSingleInstruction(
        isa::instructions::Instruction{isa::instructions::Pull{isa::instructions::Pull::ImmediateType{mask}}});

    EXPECT_EQ(0x10001000U, cpu.ViewSpecial().stack_.current.value);
    EXPECT_EQ(0xAAAA0000U, cpu.ViewScratch()[0].as_u32[0]);
    EXPECT_EQ(0xCCCC0000U, cpu.ViewScratch()[2].as_u32[0]);
    EXPECT_EQ(0x55550000U, cpu.ViewScratch()[5].as_u32[0]);
    EXPECT_FALSE(cpu.ViewSpecial().exception_.stack_fault);
    EXPECT_FALSE(cpu.ViewSpecial().exception_.bus_fault);
}

TEST_F(InstructionTest, PushByZeroAtEmptyStackIsNoOp) {
    auto& stack = cpu.GetSpecial().stack_;
    stack.base = isa::Address{0x10000000U};
    stack.current = isa::Address{0x10002000U};
    stack.limit = isa::Address{0x10002000U};

    RunSingleInstruction(
        isa::instructions::Instruction{isa::instructions::Push{isa::instructions::Push::ImmediateType{0U}}});

    EXPECT_EQ(0x10002000U, cpu.ViewSpecial().stack_.current.value);
    EXPECT_FALSE(cpu.ViewSpecial().exception_.stack_fault);
}

TEST_F(InstructionTest, PullLoadsSelectedRegistersAndMovesStackPointer) {
    auto& stack = cpu.GetSpecial().stack_;
    stack.base = isa::Address{0x10000000U};
    stack.current = isa::Address{0x10001000U};
    stack.limit = isa::Address{0x10002000U};

    ASSERT_TRUE(cpu.Poke(isa::Address{0x10001000U}, 0x11111111U));
    ASSERT_TRUE(cpu.Poke(isa::Address{0x10001004U}, 0x44444444U));
    cpu.GetScratch()[1].as_u32[0] = 0U;
    cpu.GetScratch()[4].as_u32[0] = 0U;

    RunSingleInstruction(isa::instructions::Instruction{
        isa::instructions::Pull{isa::instructions::Pull::ImmediateType{0b0000'0000'0001'0010U}}});

    EXPECT_EQ(0x10001008U, cpu.ViewSpecial().stack_.current.value);
    EXPECT_EQ(0x11111111U, cpu.ViewScratch()[1].as_u32[0]);
    EXPECT_EQ(0x44444444U, cpu.ViewScratch()[4].as_u32[0]);
    EXPECT_FALSE(cpu.ViewSpecial().exception_.stack_fault);
    EXPECT_FALSE(cpu.ViewSpecial().exception_.bus_fault);
}

TEST_F(InstructionTest, PullCanFillStackToLimit) {
    auto& stack = cpu.GetSpecial().stack_;
    stack.base = isa::Address{0x10000000U};
    stack.current = isa::Address{0x10001FF8U};
    stack.limit = isa::Address{0x10002000U};

    ASSERT_TRUE(cpu.Poke(isa::Address{0x10001FF8U}, 0x11111111U));
    ASSERT_TRUE(cpu.Poke(isa::Address{0x10001FFCU}, 0x22222222U));

    RunSingleInstruction(isa::instructions::Instruction{
        isa::instructions::Pull{isa::instructions::Pull::ImmediateType{0b0000'0000'0000'0011U}}});

    EXPECT_EQ(0x10002000U, cpu.ViewSpecial().stack_.current.value);
    EXPECT_EQ(0x11111111U, cpu.ViewScratch()[0].as_u32[0]);
    EXPECT_EQ(0x22222222U, cpu.ViewScratch()[1].as_u32[0]);
    EXPECT_FALSE(cpu.ViewSpecial().exception_.stack_fault);
}

TEST_F(InstructionTest, PushSetsStackFaultWhenStackRangeWouldBeExceeded) {
    auto& stack = cpu.GetSpecial().stack_;
    stack.base = isa::Address{0x10000FFCU};
    stack.current = isa::Address{0x10001000U};
    stack.limit = isa::Address{0x10002000U};

    RunSingleInstruction(isa::instructions::Instruction{
        isa::instructions::Push{isa::instructions::Push::ImmediateType{0b0000'0000'0000'0011U}}});

    EXPECT_TRUE(cpu.ViewSpecial().exception_.stack_fault);
    EXPECT_EQ(0x10001000U, cpu.ViewSpecial().stack_.current.value);
}

TEST_F(InstructionTest, PullSetsStackFaultWhenStackRangeWouldBeExceeded) {
    auto& stack = cpu.GetSpecial().stack_;
    stack.base = isa::Address{0x10000000U};
    stack.current = isa::Address{0x10001FFCU};
    stack.limit = isa::Address{0x10002000U};

    RunSingleInstruction(isa::instructions::Instruction{
        isa::instructions::Pull{isa::instructions::Pull::ImmediateType{0b0000'0000'0000'0011U}}});

    EXPECT_TRUE(cpu.ViewSpecial().exception_.stack_fault);
    EXPECT_EQ(0x10001FFCU, cpu.ViewSpecial().stack_.current.value);
}

TEST_F(InstructionTest, PushSetsBusFaultWhenStackAddressesAreUnmapped) {
    auto& stack = cpu.GetSpecial().stack_;
    stack.base = isa::Address{0x20000000U};
    stack.current = isa::Address{0x20000100U};
    stack.limit = isa::Address{0x20001000U};

    RunSingleInstruction(isa::instructions::Instruction{
        isa::instructions::Push{isa::instructions::Push::ImmediateType{0b0000'0000'0000'0001U}}});

    EXPECT_TRUE(cpu.ViewSpecial().exception_.bus_fault);
    EXPECT_EQ(0x200000FCU, cpu.ViewSpecial().stack_.current.value);
}

TEST_F(InstructionTest, PullSetsBusFaultWhenStackAddressesAreUnmapped) {
    auto& stack = cpu.GetSpecial().stack_;
    stack.base = isa::Address{0x20000000U};
    stack.current = isa::Address{0x20000100U};
    stack.limit = isa::Address{0x20001000U};

    RunSingleInstruction(isa::instructions::Instruction{
        isa::instructions::Pull{isa::instructions::Pull::ImmediateType{0b0000'0000'0000'0001U}}});

    EXPECT_TRUE(cpu.ViewSpecial().exception_.bus_fault);
    EXPECT_EQ(0x20000104U, cpu.ViewSpecial().stack_.current.value);
}

TEST_F(InstructionTest, CallJumpsToSystemCallHandlerAndStoresCallNumber) {
    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Call{isa::Immediate<10>{7U}}});

    EXPECT_EQ(7U, cpu.ViewSpecial().numeral_.call);
    EXPECT_EQ(kCodeAddress + 4U, cpu.ViewSpecial().return_address_.value);
    EXPECT_EQ(kSystemCallHandler, cpu.ViewSpecial().program_address_.value);
}

TEST_F(InstructionTest, TripSetsExceptionAndJumpsToTripHandler) {
    cpu.GetSpecial().mode_.privileged = 1;
    cpu.GetSpecial().mode_.nonprivileged = 0;
    RunSingleInstruction(isa::instructions::Instruction{
        isa::instructions::Trip{isa::Immediate<10>{static_cast<uint32_t>(isa::ExceptionType::Tripped)}}});

    EXPECT_TRUE(cpu.ViewSpecial().exception_.tripped);
    EXPECT_FALSE(cpu.HasBreakPoint());
    EXPECT_EQ(isa::ExceptionType::Tripped, static_cast<isa::ExceptionType>(cpu.ViewSpecial().numeral_.trip));
    EXPECT_EQ(kTripHandler, cpu.ViewSpecial().program_address_.value);
}

TEST_F(InstructionTest, TripCanAlsoSignalAndClearDebuggerBreak) {
    cpu.GetSpecial().mode_.privileged = 1;
    cpu.GetSpecial().mode_.nonprivileged = 0;
    RunSingleInstruction(isa::instructions::Instruction{
        isa::instructions::Trip{isa::Immediate<10>{static_cast<uint32_t>(isa::ExceptionType::Tripped)}, true}});

    EXPECT_TRUE(cpu.ViewSpecial().exception_.tripped);
    EXPECT_TRUE(cpu.HasBreakPoint());
    EXPECT_EQ(kTripHandler, cpu.ViewSpecial().program_address_.value);

    cpu.ClearBreakPointHit();
    EXPECT_FALSE(cpu.HasBreakPoint());
}

TEST_F(InstructionTest, ConditionalTripDoesNotSignalDebuggerBreakWhenNotTaken) {
    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Trip{
        isa::Operand{isa::Operand::Type::Evaluation, 0}, isa::Operand{isa::Operand::Type::Evaluation, 1},
        isa::Immediate<10>{static_cast<uint32_t>(isa::ExceptionType::Tripped)}, true}});

    EXPECT_FALSE(cpu.ViewSpecial().exception_.tripped);
    EXPECT_FALSE(cpu.HasBreakPoint());
}

TEST_F(InstructionTest, CompareUpdatesEvaluationFlags) {
    cpu.GetScratch()[2].as_u32[0] = 5U;
    cpu.GetScratch()[3].as_u32[0] = 9U;

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Compare{
        isa::Operand{isa::Operand::Type::Evaluation, 0}, isa::Operand{isa::Operand::Type::Scratch, 2},
        isa::Operand{isa::Operand::Type::Scratch, 3}, false}});

    auto const cmp = cpu.ViewEvaluations()[0].comparison;
    EXPECT_EQ(1U, cmp.less_than);
    EXPECT_EQ(0U, cmp.equal);
    EXPECT_EQ(0U, cmp.greater_than);
    EXPECT_EQ(1U, cmp.not_equal);
}

TEST_F(InstructionTest, BitwiseAndWritesResult) {
    cpu.GetScratch()[2].as_u32[0] = 0xF0U;
    cpu.GetScratch()[3].as_u32[0] = 0xAAU;

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Bitwise2::And(
        isa::Operand{isa::Operand::Type::Scratch, 1}, isa::Operand{isa::Operand::Type::Scratch, 2},
        isa::Operand{isa::Operand::Type::Scratch, 3})});

    EXPECT_EQ(0xA0U, cpu.ViewScratch()[1].as_u32[0]);
}

TEST_F(InstructionTest, BitwiseOrWritesResult) {
    cpu.GetScratch()[2].as_u32[0] = 0xF0U;
    cpu.GetScratch()[3].as_u32[0] = 0x0FU;

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Bitwise2::Or(
        isa::Operand{isa::Operand::Type::Scratch, 1}, isa::Operand{isa::Operand::Type::Scratch, 2},
        isa::Operand{isa::Operand::Type::Scratch, 3})});

    EXPECT_EQ(0xFFU, cpu.ViewScratch()[1].as_u32[0]);
}

TEST_F(InstructionTest, BitwiseXorWritesResult) {
    cpu.GetScratch()[2].as_u32[0] = 0xF0U;
    cpu.GetScratch()[3].as_u32[0] = 0xAAU;

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Bitwise2::Xor(
        isa::Operand{isa::Operand::Type::Scratch, 1}, isa::Operand{isa::Operand::Type::Scratch, 2},
        isa::Operand{isa::Operand::Type::Scratch, 3})});

    EXPECT_EQ(0x5AU, cpu.ViewScratch()[1].as_u32[0]);
}

TEST_F(InstructionTest, BitwiseComplementWritesResult) {
    cpu.GetScratch()[2].as_u32[0] = 0x00000000U;

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Bitwise1::Complement(
        isa::Operand{isa::Operand::Type::Scratch, 1}, isa::Operand{isa::Operand::Type::Scratch, 2})});

    EXPECT_EQ(0xFFFFFFFFU, cpu.ViewScratch()[1].as_u32[0]);
}

TEST_F(InstructionTest, BitwiseRightShiftWritesResult) {
    cpu.GetScratch()[2].as_u32[0] = 0x80U;

    RunSingleInstruction(isa::instructions::Instruction{
        isa::instructions::Bitwise1::Rsh(isa::Operand{isa::Operand::Type::Scratch, 1},
                                         isa::Operand{isa::Operand::Type::Scratch, 2}, isa::Immediate<5>{2U})});

    EXPECT_EQ(0x20U, cpu.ViewScratch()[1].as_u32[0]);
}

TEST_F(InstructionTest, BitwiseLeftShiftWritesResult) {
    cpu.GetScratch()[2].as_u32[0] = 0x11U;

    RunSingleInstruction(isa::instructions::Instruction{
        isa::instructions::Bitwise1::Lsh(isa::Operand{isa::Operand::Type::Scratch, 1},
                                         isa::Operand{isa::Operand::Type::Scratch, 2}, isa::Immediate<5>{3U})});

    EXPECT_EQ(0x88U, cpu.ViewScratch()[1].as_u32[0]);
}

TEST_F(InstructionTest, BitwiseCountOnesWritesResult) {
    cpu.GetScratch()[2].as_u32[0] = 0b10110100U;

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Bitwise1::Count(
        isa::Operand{isa::Operand::Type::Scratch, 1}, isa::Operand{isa::Operand::Type::Scratch, 2})});

    EXPECT_EQ(4U, cpu.ViewScratch()[1].as_u32[0]);
}

TEST_F(InstructionTest, BitwiseCountLeadingZerosWritesResult) {
    cpu.GetScratch()[2].as_u32[0] = 0x00FF0000U;

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Bitwise1::LeadingZeros(
        isa::Operand{isa::Operand::Type::Scratch, 1}, isa::Operand{isa::Operand::Type::Scratch, 2})});

    EXPECT_EQ(8U, cpu.ViewScratch()[1].as_u32[0]);
}

namespace {
using isa::Operand;
using isa::instructions::Bitwise1;
using isa::instructions::Bitwise2;
using isa::instructions::Instruction;
constexpr Operand S1{Operand::Type::Scratch, 1};
constexpr Operand S2{Operand::Type::Scratch, 2};
constexpr Operand S3{Operand::Type::Scratch, 3};
constexpr Operand E4{Operand::Type::Evaluation, 4};
}  // namespace

TEST_F(InstructionTest, BitwiseArithmeticShiftRightKeepsSign) {
    cpu.GetScratch()[2].as_u32[0] = 0x80000000U;
    RunSingleInstruction(Instruction{Bitwise1::Asr(S1, S2, isa::Immediate<5>{4U})});
    EXPECT_EQ(0xF8000000U, cpu.ViewScratch()[1].as_u32[0]);
}

TEST_F(InstructionTest, BitwiseRotateWrapsBitsAround) {
    cpu.GetScratch()[2].as_u32[0] = 0x80000001U;
    RunSingleInstruction(Instruction{Bitwise1::Rotate(S1, S2, isa::Immediate<5>{4U})});
    EXPECT_EQ(0x00000018U, cpu.ViewScratch()[1].as_u32[0]);
    RunSingleInstruction(Instruction{Bitwise1::Rotate(S1, S2, isa::Immediate<5>{28U})});
    EXPECT_EQ(0x18000000U, cpu.ViewScratch()[1].as_u32[0]);
}

TEST_F(InstructionTest, BitwiseNotIsLogical) {
    cpu.GetScratch()[2].as_u32[0] = 0x1234U;
    RunSingleInstruction(Instruction{Bitwise1::Not(S1, S2)});
    EXPECT_EQ(0U, cpu.ViewScratch()[1].as_u32[0]);
    cpu.GetScratch()[2].as_u32[0] = 0U;
    RunSingleInstruction(Instruction{Bitwise1::Not(S1, S2)});
    EXPECT_EQ(0xFFFFFFFFU, cpu.ViewScratch()[1].as_u32[0]);
}

TEST_F(InstructionTest, BitwiseSetClearToggleBit) {
    cpu.GetScratch()[2].as_u32[0] = 0x0000000FU;
    RunSingleInstruction(Instruction{Bitwise1::Set(S1, S2, isa::Immediate<5>{8U})});
    EXPECT_EQ(0x0000010FU, cpu.ViewScratch()[1].as_u32[0]);
    RunSingleInstruction(Instruction{Bitwise1::Clear(S1, S2, isa::Immediate<5>{0U})});
    EXPECT_EQ(0x0000000EU, cpu.ViewScratch()[1].as_u32[0]);
    RunSingleInstruction(Instruction{Bitwise1::Toggle(S1, S2, isa::Immediate<5>{31U})});
    EXPECT_EQ(0x8000000FU, cpu.ViewScratch()[1].as_u32[0]);
}

TEST_F(InstructionTest, BitwiseReverseBitsWithinUnits) {
    cpu.GetScratch()[2].as_u32[0] = 0x01020304U;
    RunSingleInstruction(Instruction{Bitwise1::ReverseBytes(S1, S2)});
    EXPECT_EQ(0x8040C020U, cpu.ViewScratch()[1].as_u32[0]);
    RunSingleInstruction(Instruction{Bitwise1::ReverseHalf(S1, S2)});
    EXPECT_EQ(0x408020C0U, cpu.ViewScratch()[1].as_u32[0]);
    cpu.GetScratch()[2].as_u32[0] = 0x00000001U;
    RunSingleInstruction(Instruction{Bitwise1::ReverseWord(S1, S2)});
    EXPECT_EQ(0x80000000U, cpu.ViewScratch()[1].as_u32[0]);
}

TEST_F(InstructionTest, BitwiseSetsArithmeticFlagsWhenEvaluated) {
    cpu.GetScratch()[2].as_u32[0] = 0xF0F0F0F0U;
    cpu.GetScratch()[3].as_u32[0] = 0x0F0F0F0FU;
    RunSingleInstruction(Instruction{Bitwise2::And(S1, S2, S3).Evaluate(E4)});
    EXPECT_EQ(0U, cpu.ViewScratch()[1].as_u32[0]);
    EXPECT_EQ(isa::to_underlying(isa::EvaluationType::Arithmetic), cpu.ViewEvaluations()[4].arithmetic.type);
    EXPECT_EQ(1U, cpu.ViewEvaluations()[4].arithmetic.zero);
    EXPECT_EQ(1U, cpu.ViewEvaluations()[4].arithmetic.positive);

    RunSingleInstruction(Instruction{Bitwise2::Or(S1, S2, S3).Evaluate(E4)});
    EXPECT_EQ(0U, cpu.ViewEvaluations()[4].arithmetic.zero);
    EXPECT_EQ(0U, cpu.ViewEvaluations()[4].arithmetic.positive);

    RunSingleInstruction(Instruction{Bitwise1::Count(S1, S2).Evaluate(E4)});
    EXPECT_EQ(1U, cpu.ViewEvaluations()[4].arithmetic.positive);
}

TEST_F(InstructionTest, BitwiseWithoutEvaluateLeavesEvaluationUntouched) {
    cpu.GetScratch()[2].as_u32[0] = 1U;
    cpu.GetScratch()[3].as_u32[0] = 2U;
    const auto before = cpu.ViewEvaluations()[4].value;
    RunSingleInstruction(Instruction{Bitwise2::Or(S1, S2, S3)});
    EXPECT_EQ(before, cpu.ViewEvaluations()[4].value);
}

TEST_F(InstructionTest, BitwiseFormatting) {
    std::ostringstream os;
    os << Instruction{Bitwise1::Set(S1, S2, isa::Immediate<5>{3U}).Evaluate(E4)} << "|"
       << Instruction{Bitwise1::Not(S1, S2)} << "|" << Instruction{Bitwise1::ReverseHalf(S1, S2)} << "|"
       << Instruction{Bitwise2::Xor(S1, S2, S3).Evaluate(E4)};
    EXPECT_EQ("bset S1, S2, #3 : E4|bnot S1, S2|brev.h S1, S2|bxor S1, S2, S3 : E4", os.str());
}

TEST_F(InstructionTest, SignExtendWidensByteAndHalfWord) {
    cpu.GetScratch()[2].as_u32[0] = 0x12345680U;
    RunSingleInstruction(Instruction{isa::instructions::Extend::Sign(S1, S2, isa::Size::Byte)});
    EXPECT_EQ(0xFFFFFF80U, cpu.ViewScratch()[1].as_u32[0]);
    cpu.GetScratch()[2].as_u32[0] = 0x12348000U;
    RunSingleInstruction(Instruction{isa::instructions::Extend::Sign(S1, S2, isa::Size::HalfWord)});
    EXPECT_EQ(0xFFFF8000U, cpu.ViewScratch()[1].as_u32[0]);
    cpu.GetScratch()[2].as_u32[0] = 0xFFFFFF7FU;
    RunSingleInstruction(Instruction{isa::instructions::Extend::Sign(S1, S2, isa::Size::Byte)});
    EXPECT_EQ(0x0000007FU, cpu.ViewScratch()[1].as_u32[0]);
}

TEST_F(InstructionTest, ZeroExtendClearsUpperBits) {
    cpu.GetScratch()[2].as_u32[0] = 0xFFFFFF80U;
    RunSingleInstruction(Instruction{isa::instructions::Extend::Zero(S1, S2, isa::Size::Byte)});
    EXPECT_EQ(0x00000080U, cpu.ViewScratch()[1].as_u32[0]);
    cpu.GetScratch()[2].as_u32[0] = 0xFFFF8000U;
    RunSingleInstruction(Instruction{isa::instructions::Extend::Zero(S1, S2, isa::Size::HalfWord)});
    EXPECT_EQ(0x00008000U, cpu.ViewScratch()[1].as_u32[0]);
}

TEST_F(InstructionTest, ExtendSetsFlagsAndFormats) {
    cpu.GetScratch()[2].as_u32[0] = 0x80U;
    RunSingleInstruction(Instruction{isa::instructions::Extend::Sign(S1, S2, isa::Size::Byte).Evaluate(E4)});
    EXPECT_EQ(0U, cpu.ViewEvaluations()[4].arithmetic.positive);
    EXPECT_EQ(0U, cpu.ViewEvaluations()[4].arithmetic.zero);
    std::ostringstream os;
    os << Instruction{isa::instructions::Extend::Sign(S1, S2, isa::Size::Byte).Evaluate(E4)} << "|"
       << Instruction{isa::instructions::Extend::Zero(S1, S2, isa::Size::HalfWord)};
    EXPECT_EQ("sext.b S1, S2 : E4|zext.h S1, S2", os.str());
}

TEST_F(InstructionTest, ZeroLeapAndArithmeticFormatting) {
    std::ostringstream os;
    os << Instruction{isa::instructions::Zero{Operand{Operand::Type::Mask, isa::Immediate<16>{0b101U}},
                                              isa::RegisterType::Evaluation}}
       << "|" << Instruction{isa::instructions::Leap{S1, isa::instructions::Leap::ImmediateType{-3}, true}} << "|"
       << Instruction{isa::instructions::Leap{E4, Operand{Operand::Type::Evaluation, 5}, S1,
                                              isa::instructions::Leap::ImmediateType{2}}}
       << "|" << Instruction{isa::instructions::LeapImmediate{isa::Address{0x100U}, true}} << "|"
       << Instruction{isa::instructions::Arithmetic::Adds(S1, S2, S3, isa::instructions::Arithmetic::Size::HalfWord)}
       << "|" << Instruction{isa::instructions::Arithmetic::AdduSat(S1, S2, S3)};
    EXPECT_EQ(
        "zero.e 0b0000000000000101|leap.s S1, #-3|leap E4, E5, S1, #2|leap.s #0x00000100|add.s16 S1, S2, S3|"
        "add.u32.sat S1, S2, S3",
        os.str());
}

TEST_F(InstructionTest, NegateWordNegatesSignedValue) {
    cpu.GetScratch()[2].as_s32[0] = 42;
    RunSingleInstruction(Instruction{isa::instructions::Negate::Make(S1, S2)});
    EXPECT_EQ(-42, cpu.ViewScratch()[1].as_s32[0]);
}

TEST_F(InstructionTest, NegateByteWrapsOrSaturatesAtMinimum) {
    cpu.GetScratch()[2].as_s08[0] = -128;
    RunSingleInstruction(Instruction{isa::instructions::Negate::Make(S1, S2, isa::Size::Byte).Evaluate(E4)});
    EXPECT_EQ(-128, cpu.ViewScratch()[1].as_s08[0]);
    EXPECT_EQ(1U, cpu.ViewEvaluations()[4].arithmetic.overflow);
    RunSingleInstruction(Instruction{isa::instructions::Negate::Make(S1, S2, isa::Size::Byte, true)});
    EXPECT_EQ(127, cpu.ViewScratch()[1].as_s08[0]);
}

TEST_F(InstructionTest, NegateSetsFlagsAndFormats) {
    cpu.GetScratch()[2].as_s32[0] = 0;
    RunSingleInstruction(Instruction{isa::instructions::Negate::Make(S1, S2).Evaluate(E4)});
    EXPECT_EQ(1U, cpu.ViewEvaluations()[4].arithmetic.zero);
    std::ostringstream os;
    os << Instruction{isa::instructions::Negate::Make(S1, S2, isa::Size::HalfWord, true).Evaluate(E4)};
    EXPECT_EQ("neg.s16.sat S1, S2 : E4", os.str());
}

TEST_F(InstructionTest, ArithmeticAdditionWritesResult) {
    cpu.GetScratch()[2].as_u32[0] = 12U;
    cpu.GetScratch()[3].as_u32[0] = 30U;

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Arithmetic::Addu(
        isa::Operand{isa::Operand::Type::Scratch, 1}, isa::Operand{isa::Operand::Type::Scratch, 2},
        isa::Operand{isa::Operand::Type::Scratch, 3})});

    EXPECT_EQ(42U, cpu.ViewScratch()[1].as_u32[0]);
}

TEST_F(InstructionTest, ArithmeticSubtractionWritesResult) {
    cpu.GetScratch()[2].as_u32[0] = 40U;
    cpu.GetScratch()[3].as_u32[0] = 2U;

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Arithmetic::Subu(
        isa::Operand{isa::Operand::Type::Scratch, 1}, isa::Operand{isa::Operand::Type::Scratch, 2},
        isa::Operand{isa::Operand::Type::Scratch, 3})});

    EXPECT_EQ(38U, cpu.ViewScratch()[1].as_u32[0]);
}

TEST_F(InstructionTest, ArithmeticMultiplyWritesResult) {
    cpu.GetScratch()[2].as_u32[0] = 6U;
    cpu.GetScratch()[3].as_u32[0] = 7U;

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Arithmetic::Mulu(
        isa::Operand{isa::Operand::Type::Scratch, 1}, isa::Operand{isa::Operand::Type::Scratch, 2},
        isa::Operand{isa::Operand::Type::Scratch, 3})});

    EXPECT_EQ(42U, cpu.ViewScratch()[1].as_u32[0]);
}

TEST_F(InstructionTest, ArithmeticDivideWritesResult) {
    cpu.GetScratch()[2].as_u32[0] = 84U;
    cpu.GetScratch()[3].as_u32[0] = 2U;

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Arithmetic::Divu(
        isa::Operand{isa::Operand::Type::Scratch, 1}, isa::Operand{isa::Operand::Type::Scratch, 2},
        isa::Operand{isa::Operand::Type::Scratch, 3})});

    EXPECT_EQ(42U, cpu.ViewScratch()[1].as_u32[0]);
}

TEST_F(InstructionTest, ArithmeticModuloWritesResult) {
    cpu.GetScratch()[2].as_u32[0] = 85U;
    cpu.GetScratch()[3].as_u32[0] = 43U;

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Arithmetic::Modu(
        isa::Operand{isa::Operand::Type::Scratch, 1}, isa::Operand{isa::Operand::Type::Scratch, 2},
        isa::Operand{isa::Operand::Type::Scratch, 3})});

    EXPECT_EQ(42U, cpu.ViewScratch()[1].as_u32[0]);
}

TEST_F(InstructionTest, FloatingAbsWritesAbsoluteValue) {
    cpu.GetScratch()[2].as_float[0] = -3.25F;

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Precision1::FAbs(
        isa::Operand{isa::Operand::Type::Scratch, 1}, isa::Operand{isa::Operand::Type::Scratch, 2})});

    EXPECT_FLOAT_EQ(3.25F, cpu.ViewScratch()[1].as_float[0]);
}

TEST_F(InstructionTest, FloatingNegateWritesNegatedValue) {
    cpu.GetScratch()[2].as_float[0] = 6.5F;

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Precision1::FNeg(
        isa::Operand{isa::Operand::Type::Scratch, 1}, isa::Operand{isa::Operand::Type::Scratch, 2})});

    EXPECT_FLOAT_EQ(-6.5F, cpu.ViewScratch()[1].as_float[0]);
}

TEST_F(InstructionTest, FloatingFloorWritesFlooredValue) {
    cpu.GetScratch()[2].as_float[0] = 3.75F;

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Precision1::Floor(
        isa::Operand{isa::Operand::Type::Scratch, 1}, isa::Operand{isa::Operand::Type::Scratch, 2})});

    EXPECT_FLOAT_EQ(3.0F, cpu.ViewScratch()[1].as_float[0]);
}

TEST_F(InstructionTest, FloatingCeilWritesCeiledValue) {
    cpu.GetScratch()[2].as_float[0] = 3.25F;

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Precision1::Ceil(
        isa::Operand{isa::Operand::Type::Scratch, 1}, isa::Operand{isa::Operand::Type::Scratch, 2})});

    EXPECT_FLOAT_EQ(4.0F, cpu.ViewScratch()[1].as_float[0]);
}

TEST_F(InstructionTest, FloatingConvertFloatToIntTruncatesAndSaturates) {
    using isa::Operand;
    auto convert = [&](float value) {
        cpu.GetScratch()[1].as_float[0] = value;
        RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Precision1::Convert(
            Operand{Operand::Type::Scratch, 0}, Operand{Operand::Type::Scratch, 1}, true)});
        return cpu.ViewScratch()[0].as_s32[0];
    };
    EXPECT_EQ(3, convert(3.9F));
    EXPECT_EQ(-3, convert(-3.9F));
    EXPECT_EQ(std::numeric_limits<int32_t>::max(), convert(1e20F));
    EXPECT_EQ(std::numeric_limits<int32_t>::min(), convert(-1e20F));
}

TEST_F(InstructionTest, FloatingConvertIntToFloat) {
    using isa::Operand;
    cpu.GetScratch()[1].as_s32[0] = -42;
    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Precision1::Convert(
        Operand{Operand::Type::Scratch, 0}, Operand{Operand::Type::Scratch, 1}, false)});
    EXPECT_FLOAT_EQ(-42.0F, cpu.ViewScratch()[0].as_float[0]);
}

TEST_F(InstructionTest, ConditionalFloatingAddSetsPrecisionFlags) {
    using isa::Operand;
    auto add = [&](float a, float b) {
        cpu.GetScratch()[1].as_float[0] = a;
        cpu.GetScratch()[2].as_float[0] = b;
        RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Precision2::FAdd(
            Operand{Operand::Type::Scratch, 0}, Operand{Operand::Type::Scratch, 1}, Operand{Operand::Type::Scratch, 2},
            Operand{Operand::Type::Evaluation, 3})});
        return cpu.ViewEvaluations()[3].precision;
    };
    auto exact = add(1.0F, 2.0F);
    EXPECT_EQ(isa::to_underlying(isa::EvaluationType::Precision), exact.type);
    EXPECT_EQ(0U, exact.inexact);
    EXPECT_EQ(0U, exact.rounded);
    auto inexact = add(1.0F, 1e-10F);
    EXPECT_EQ(1U, inexact.inexact);
    EXPECT_EQ(1U, inexact.rounded);
}

TEST_F(InstructionTest, ConditionalFloatingMultiplySetsUnderflowAndSubnormal) {
    using isa::Operand;
    cpu.GetScratch()[1].as_float[0] = 1e-30F;
    cpu.GetScratch()[2].as_float[0] = 1e-10F;
    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Precision2::FMul(
        Operand{Operand::Type::Scratch, 0}, Operand{Operand::Type::Scratch, 1}, Operand{Operand::Type::Scratch, 2},
        Operand{Operand::Type::Evaluation, 3})});
    EXPECT_EQ(1U, cpu.ViewEvaluations()[3].precision.underflow);
    EXPECT_EQ(1U, cpu.ViewEvaluations()[3].precision.inexact);
}

TEST_F(InstructionTest, UnconditionalFloatingAddLeavesEvaluationUntouched) {
    using isa::Operand;
    cpu.GetScratch()[1].as_float[0] = 1.0F;
    cpu.GetScratch()[2].as_float[0] = 1e-10F;
    const auto before = cpu.ViewEvaluations()[3].value;
    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Precision2::FAdd(
        Operand{Operand::Type::Scratch, 0}, Operand{Operand::Type::Scratch, 1}, Operand{Operand::Type::Scratch, 2})});
    EXPECT_EQ(before, cpu.ViewEvaluations()[3].value);
}

TEST_F(InstructionTest, FloatingFractionalWritesFractionalPart) {
    cpu.GetScratch()[2].as_float[0] = 3.75F;

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Precision1::Fractional(
        isa::Operand{isa::Operand::Type::Scratch, 1}, isa::Operand{isa::Operand::Type::Scratch, 2})});

    EXPECT_FLOAT_EQ(0.75F, cpu.ViewScratch()[1].as_float[0]);
}

TEST_F(InstructionTest, FloatingAdditionWritesSum) {
    cpu.GetScratch()[2].as_float[0] = 1.5F;
    cpu.GetScratch()[3].as_float[0] = 2.25F;

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Precision2::FAdd(
        isa::Operand{isa::Operand::Type::Scratch, 1}, isa::Operand{isa::Operand::Type::Scratch, 2},
        isa::Operand{isa::Operand::Type::Scratch, 3})});

    EXPECT_FLOAT_EQ(3.75F, cpu.ViewScratch()[1].as_float[0]);
}

TEST_F(InstructionTest, FloatingSubtractionWritesDifference) {
    cpu.GetScratch()[2].as_float[0] = 5.0F;
    cpu.GetScratch()[3].as_float[0] = 1.5F;

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Precision2::FSub(
        isa::Operand{isa::Operand::Type::Scratch, 1}, isa::Operand{isa::Operand::Type::Scratch, 2},
        isa::Operand{isa::Operand::Type::Scratch, 3})});

    EXPECT_FLOAT_EQ(3.5F, cpu.ViewScratch()[1].as_float[0]);
}

TEST_F(InstructionTest, FloatingMultiplicationWritesProduct) {
    cpu.GetScratch()[2].as_float[0] = 2.5F;
    cpu.GetScratch()[3].as_float[0] = 3.0F;

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Precision2::FMul(
        isa::Operand{isa::Operand::Type::Scratch, 1}, isa::Operand{isa::Operand::Type::Scratch, 2},
        isa::Operand{isa::Operand::Type::Scratch, 3})});

    EXPECT_FLOAT_EQ(7.5F, cpu.ViewScratch()[1].as_float[0]);
}

TEST_F(InstructionTest, FloatingDivisionWritesQuotient) {
    cpu.GetScratch()[2].as_float[0] = 7.5F;
    cpu.GetScratch()[3].as_float[0] = 2.5F;

    RunSingleInstruction(isa::instructions::Instruction{isa::instructions::Precision2::FDiv(
        isa::Operand{isa::Operand::Type::Scratch, 1}, isa::Operand{isa::Operand::Type::Scratch, 2},
        isa::Operand{isa::Operand::Type::Scratch, 3})});

    EXPECT_FLOAT_EQ(3.0F, cpu.ViewScratch()[1].as_float[0]);
}
