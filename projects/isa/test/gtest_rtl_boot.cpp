#include <array>
#include <cstdint>

#include <gtest/gtest.h>

#include <Vboot.h>
#include <isa/cpu.hpp>

namespace {

constexpr uint32_t Mask(size_t index) {
    return 1U << static_cast<uint32_t>(index);
}

class RtlBootTest : public ::testing::Test {
protected:
    Vboot dut_;

    void SetUp() override {
        dut_.clk = 0;
        dut_.reset = 1;
        dut_.mem_req_ready = 0;
        dut_.mem_rsp_valid = 0;
        dut_.mem_rsp_data = 0;
        dut_.mem_rsp_fault = 0;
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
};

TEST_F(RtlBootTest, ReadsAllFiveBootWordsAndEmitsExpectedCsrWrites) {
    struct BootStep {
        uint32_t offset;
        uint32_t data;
        uint32_t expected_csr_we;
        bool expected_done;
    };

    std::array<BootStep, 5> const steps{{
        {0U, 0x0010F000U, Mask(isa::special::StackLimit) | Mask(isa::special::StackCurrent), false},
        {4U, 0x00100000U, Mask(isa::special::StackBase), false},
        {8U, 0x0010E000U, Mask(isa::special::ExceptionStackLimit) | Mask(isa::special::ExceptionStackCurrent), false},
        {12U, 0x0010D000U, Mask(isa::special::ExceptionStackBase), false},
        {16U, 0x00100100U, Mask(isa::special::ProgramAddress) | Mask(isa::special::ReturnAddress), true},
    }};

    for (auto const& step : steps) {
        EXPECT_FALSE(dut_.booted);
        EXPECT_TRUE(dut_.mem_req_valid);
        EXPECT_FALSE(dut_.mem_rsp_ready);
        EXPECT_EQ(isa::DefaultVectorTableAddress.value + step.offset, dut_.mem_addr);
        EXPECT_EQ(0U, dut_.csr_we);
        EXPECT_FALSE(dut_.done);

        // Accept request.
        dut_.mem_req_ready = 1;
        Clock();
        dut_.mem_req_ready = 0;

        // Present response.
        dut_.mem_rsp_valid = 1;
        dut_.mem_rsp_data = step.data;
        dut_.mem_rsp_fault = 0;
        dut_.eval();

        EXPECT_FALSE(dut_.booted);
        EXPECT_FALSE(dut_.mem_req_valid);
        EXPECT_TRUE(dut_.mem_rsp_ready);
        EXPECT_EQ(step.expected_csr_we, dut_.csr_we);
        EXPECT_EQ(step.data, dut_.csr_wdata);
        EXPECT_EQ(step.expected_done, static_cast<bool>(dut_.done));

        Clock();
        dut_.mem_rsp_valid = 0;
        dut_.eval();
    }

    // Boot is complete and remains quiescent.
    EXPECT_TRUE(dut_.booted);
    EXPECT_FALSE(dut_.mem_req_valid);
    EXPECT_FALSE(dut_.mem_rsp_ready);
    EXPECT_EQ(0U, dut_.csr_we);
    EXPECT_FALSE(dut_.done);

    dut_.mem_req_ready = 1;
    dut_.mem_rsp_valid = 1;
    dut_.mem_rsp_data = 0xDEADBEEFU;
    Clock();
    EXPECT_TRUE(dut_.booted);
    EXPECT_FALSE(dut_.mem_req_valid);
    EXPECT_FALSE(dut_.mem_rsp_ready);
    EXPECT_EQ(0U, dut_.csr_we);
}

TEST_F(RtlBootTest, HoldsRequestAndResponseThroughVariableLatency) {
    // Backpressure request for 4 cycles.
    for (int i = 0; i < 4; ++i) {
        EXPECT_TRUE(dut_.mem_req_valid);
        EXPECT_EQ(isa::DefaultVectorTableAddress.value, dut_.mem_addr);
        EXPECT_EQ(0U, dut_.csr_we);
        Clock();
    }

    dut_.mem_req_ready = 1;
    Clock();
    dut_.mem_req_ready = 0;

    // Delay response for 5 cycles.
    for (int i = 0; i < 5; ++i) {
        EXPECT_FALSE(dut_.mem_req_valid);
        EXPECT_TRUE(dut_.mem_rsp_ready);
        EXPECT_EQ(0U, dut_.csr_we);
        EXPECT_FALSE(dut_.done);
        Clock();
    }

    // Response arrives and advances to slot 1.
    dut_.mem_rsp_valid = 1;
    dut_.mem_rsp_data = 0x12345678U;
    dut_.eval();
    EXPECT_EQ(Mask(isa::special::StackLimit) | Mask(isa::special::StackCurrent), dut_.csr_we);
    EXPECT_EQ(0x12345678U, dut_.csr_wdata);
    Clock();
    dut_.mem_rsp_valid = 0;
    dut_.eval();

    EXPECT_TRUE(dut_.mem_req_valid);
    EXPECT_EQ(isa::DefaultVectorTableAddress.value + 4U, dut_.mem_addr);
}

TEST_F(RtlBootTest, FaultingReadsSuppressCsrWritesAndStillCompleteBoot) {
    std::array<bool, 5> const fault_slot{{true, false, false, true, true}};

    for (size_t slot = 0; slot < fault_slot.size(); ++slot) {
        dut_.mem_req_ready = 1;
        Clock();
        dut_.mem_req_ready = 0;

        dut_.mem_rsp_valid = 1;
        dut_.mem_rsp_data = 0xCAFE0000U + static_cast<uint32_t>(slot);
        dut_.mem_rsp_fault = fault_slot[slot] ? 1 : 0;
        dut_.eval();

        if (fault_slot[slot]) {
            EXPECT_EQ(0U, dut_.csr_we) << "faulting boot read must not write CSRs (slot " << slot << ")";
        } else {
            EXPECT_NE(0U, dut_.csr_we) << "non-faulting boot read should write CSRs (slot " << slot << ")";
        }
        EXPECT_EQ(slot == 4U, static_cast<bool>(dut_.done));

        Clock();
        dut_.mem_rsp_valid = 0;
        dut_.mem_rsp_fault = 0;
        dut_.eval();
    }

    EXPECT_TRUE(dut_.booted);
}

TEST_F(RtlBootTest, ResetWhileBootedRestartsSequenceFromSlotZero) {
    // Finish boot.
    for (int slot = 0; slot < 5; ++slot) {
        dut_.mem_req_ready = 1;
        Clock();
        dut_.mem_req_ready = 0;
        dut_.mem_rsp_valid = 1;
        dut_.mem_rsp_data = 0x00100000U;
        Clock();
        dut_.mem_rsp_valid = 0;
    }
    ASSERT_TRUE(dut_.booted);

    // Assert reset and check bus signals stay masked during reset.
    dut_.reset = 1;
    dut_.eval();
    EXPECT_FALSE(dut_.mem_req_valid);
    EXPECT_FALSE(dut_.mem_rsp_ready);
    EXPECT_EQ(0U, dut_.csr_we);
    Clock();

    dut_.reset = 0;
    dut_.eval();
    EXPECT_FALSE(dut_.booted);
    EXPECT_TRUE(dut_.mem_req_valid);
    EXPECT_EQ(isa::DefaultVectorTableAddress.value, dut_.mem_addr);
}

}  // namespace
