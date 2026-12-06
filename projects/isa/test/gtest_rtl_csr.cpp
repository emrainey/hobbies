#include <cstddef>
#include <cstdint>

#include <gtest/gtest.h>

#include <Vcsr.h>
#include <isa/cpu.hpp>

namespace {

class RtlCsrTest : public ::testing::Test {
protected:
    Vcsr dut_;

    void SetUp() override {
        dut_.clk = 0;
        dut_.reset = 1;
        for (size_t i = 0; i < isa::CountOfSpecialRegisters; ++i) {
            dut_.next[i] = 0U;
        }
        Clock();
        dut_.reset = 0;
        dut_.eval();
    }

    void Clock() {
        dut_.clk = 0;
        dut_.eval();
        dut_.clk = 1;
        dut_.eval();
        dut_.clk = 0;
        dut_.eval();
    }

    /// Mirrors Processor::Reset() before vector-table boot fills in the handlers.
    static isa::Special ResetDefaults() {
        isa::Special expected{};
        expected.exception_mask_.EnableAll();
        return expected;
    }

    /// Mirrors processor.sv's default hold pattern: copy current state into next.
    void HoldCurrent() {
        for (size_t i = 0; i < isa::CountOfSpecialRegisters; ++i) {
            dut_.next[i] = dut_.value[i];
        }
    }
};

TEST_F(RtlCsrTest, ResetMatchesArchitecturalDefaults) {
    isa::Special const expected = ResetDefaults();
    ASSERT_EQ(isa::CountOfSpecialRegisters, std::size(dut_.value));
    for (size_t i = 0; i < isa::CountOfSpecialRegisters; ++i) {
        EXPECT_EQ(expected.as_word(i).as_u32[0], dut_.value[i]) << "special[" << i << "]";
    }
    EXPECT_EQ(isa::DefaultVectorTableAddress.value, dut_.value[isa::special::VectorTableAddress]);
    EXPECT_EQ(0x00000004U, dut_.value[isa::special::Mode]);
    EXPECT_EQ(0xFFFFFFFFU, dut_.value[isa::special::ExceptionMask]);
}

TEST_F(RtlCsrTest, ResetIgnoresNextInputs) {
    dut_.reset = 1;
    for (size_t i = 0; i < isa::CountOfSpecialRegisters; ++i) {
        dut_.next[i] = 0xA5A50000U | static_cast<uint32_t>(i);
    }
    Clock();
    dut_.reset = 0;
    dut_.eval();

    isa::Special const expected = ResetDefaults();
    for (size_t i = 0; i < isa::CountOfSpecialRegisters; ++i) {
        EXPECT_EQ(expected.as_word(i).as_u32[0], dut_.value[i]) << "special[" << i << "]";
    }
}

TEST_F(RtlCsrTest, CapturesNextVectorOnRisingEdgeOnly) {
    for (size_t i = 0; i < isa::CountOfSpecialRegisters; ++i) {
        dut_.next[i] = 0x10000000U + static_cast<uint32_t>(i * 0x1111U);
    }
    dut_.eval();

    // Before the rising edge, values must still reflect the reset state.
    EXPECT_EQ(isa::DefaultVectorTableAddress.value, dut_.value[isa::special::VectorTableAddress]);
    EXPECT_EQ(0U, dut_.value[isa::special::ProgramAddress]);

    Clock();
    for (size_t i = 0; i < isa::CountOfSpecialRegisters; ++i) {
        EXPECT_EQ(0x10000000U + static_cast<uint32_t>(i * 0x1111U), dut_.value[i]) << "special[" << i << "]";
    }
}

TEST_F(RtlCsrTest, HoldPatternPreservesUntouchedRegisters) {
    HoldCurrent();
    dut_.next[isa::special::ProgramAddress] = 0x00100100U;
    dut_.next[isa::special::ReturnAddress] = 0x00100104U;
    dut_.next[isa::special::PerformanceCounter] = 1U;
    Clock();

    EXPECT_EQ(0x00100100U, dut_.value[isa::special::ProgramAddress]);
    EXPECT_EQ(0x00100104U, dut_.value[isa::special::ReturnAddress]);
    EXPECT_EQ(1U, dut_.value[isa::special::PerformanceCounter]);
    EXPECT_EQ(isa::DefaultVectorTableAddress.value, dut_.value[isa::special::VectorTableAddress]);
    EXPECT_EQ(0x00000004U, dut_.value[isa::special::Mode]);
    EXPECT_EQ(0xFFFFFFFFU, dut_.value[isa::special::ExceptionMask]);

    HoldCurrent();
    dut_.next[isa::special::PerformanceCounter] = 2U;
    Clock();

    EXPECT_EQ(0x00100100U, dut_.value[isa::special::ProgramAddress]);
    EXPECT_EQ(0x00100104U, dut_.value[isa::special::ReturnAddress]);
    EXPECT_EQ(2U, dut_.value[isa::special::PerformanceCounter]);
}

TEST_F(RtlCsrTest, SubsequentResetRestoresDefaults) {
    for (size_t i = 0; i < isa::CountOfSpecialRegisters; ++i) {
        dut_.next[i] = 0xDEAD0000U | static_cast<uint32_t>(i);
    }
    Clock();

    dut_.reset = 1;
    Clock();
    dut_.reset = 0;
    dut_.eval();

    isa::Special const expected = ResetDefaults();
    for (size_t i = 0; i < isa::CountOfSpecialRegisters; ++i) {
        EXPECT_EQ(expected.as_word(i).as_u32[0], dut_.value[i]) << "special[" << i << "]";
    }
}

}  // namespace
