#include <array>
#include <cstdint>

#include <gtest/gtest.h>

#include <Vmem_stage.h>
#include <isa/cpu.hpp>

namespace {

constexpr uint8_t kNoPorts = 0b00;
constexpr uint8_t kFirstPort = 0b01;
constexpr uint8_t kBothPorts = 0b11;

template <typename I>
uint32_t Encode(I const& instruction) {
    return isa::instructions::Instruction{instruction}.raw;
}

uint8_t Opcode(isa::Operator op) {
    return static_cast<uint8_t>(op);
}

class RtlMemStageTest : public ::testing::Test {
protected:
    Vmem_stage dut_;

    void SetUp() override {
        dut_.clk = 0;
        dut_.reset = 1;
        DriveIdle();
        Clock();
        dut_.reset = 0;
        dut_.eval();
    }

    void DriveIdle() {
        dut_.start = 0;
        dut_.decoded_op = Opcode(isa::Operator::None);
        dut_.view = 0U;
        dut_.program_address = 0x00100100U;
        dut_.stack_base = 0x00100000U;
        dut_.stack_current = 0x0010F000U;
        dut_.stack_limit = 0x0010F000U;
        dut_.s_read_data[0] = 0U;
        dut_.s_read_data[1] = 0U;
        dut_.mem_req_ready = 0;
        dut_.mem_rsp_valid = 0;
        dut_.mem_rsp_data = 0U;
        dut_.mem_rsp_fault = 0;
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

TEST_F(RtlMemStageTest, ValidatesLoadAndSaveEncodings) {
    using isa::Operand;
    using namespace isa::instructions;

    auto check = [this](uint32_t word, isa::Operator op) {
        dut_.decoded_op = Opcode(op);
        dut_.view = word;
        dut_.eval();
        return static_cast<bool>(dut_.encoding_valid);
    };

    // Valid byte, half, word encodings.
    EXPECT_TRUE(check(Encode(Load::Byte(Operand{Operand::Type::Scratch, 1}, Operand{Operand::Type::Scratch, 2}, 3U)),
                      isa::Operator::Load));
    EXPECT_TRUE(
        check(Encode(Load::HalfWord(Operand{Operand::Type::Scratch, 1}, Operand{Operand::Type::Scratch, 2}, 1U)),
              isa::Operator::Load));
    EXPECT_TRUE(check(Encode(Save::Word(Operand{Operand::Type::Scratch, 1}, Operand{Operand::Type::Scratch, 2})),
                      isa::Operator::Save));

    // Invalid half shift (2) and word shift (1).
    auto bad_half = Load::HalfWord(Operand{Operand::Type::Scratch, 1}, Operand{Operand::Type::Scratch, 2}, 0U);
    bad_half.shift = 2U;
    EXPECT_FALSE(check(Encode(bad_half), isa::Operator::Load));

    auto bad_word = Save::Word(Operand{Operand::Type::Scratch, 1}, Operand{Operand::Type::Scratch, 2});
    bad_word.shift = 1U;
    EXPECT_FALSE(check(Encode(bad_word), isa::Operator::Save));

    // Special bases: 0 (PA) and 4 (SCA) valid; others invalid.
    EXPECT_TRUE(check(Encode(Load::FromProgramAddress(Operand{Operand::Type::Scratch, 1})), isa::Operator::Load));
    EXPECT_TRUE(check(Encode(Load::FromStack(Operand{Operand::Type::Scratch, 1})), isa::Operator::Load));
    auto bad_special = Load::FromStack(Operand{Operand::Type::Scratch, 1});
    bad_special.base = 2U;
    EXPECT_FALSE(check(Encode(bad_special), isa::Operator::Load));
}

TEST_F(RtlMemStageTest, LoadSubWordAndPostIncrement) {
    using isa::Operand;
    using namespace isa::instructions;

    // Load halfword (lane 1) into S3 from [S2], post-increment S2 by 4 (inc_or_off == true -> off == 0).
    uint32_t const word = Encode(Load::HalfWord(Operand{Operand::Type::Scratch, 3}, Operand{Operand::Type::Scratch, 2},
                                                1U, Load::ImmediateType{4U}, /*inc_or_off=*/true));
    dut_.start = 1;
    dut_.decoded_op = Opcode(isa::Operator::Load);
    dut_.view = word;
    dut_.s_read_data[0] = 0x00102000U;
    dut_.eval();

    EXPECT_TRUE(dut_.is_op);
    EXPECT_FALSE(dut_.accepted);
    EXPECT_TRUE(dut_.mem_req_valid);
    EXPECT_FALSE(dut_.mem_write);
    EXPECT_EQ(0x00102000U, dut_.mem_addr);
    EXPECT_EQ(kFirstPort, dut_.s_read_control);
    EXPECT_EQ(2U, dut_.s_read_index[0]);

    // Accept request.
    dut_.mem_req_ready = 1;
    dut_.eval();
    EXPECT_TRUE(dut_.accepted);
    Clock();
    dut_.start = 0;
    dut_.mem_req_ready = 0;

    // Present response.
    dut_.mem_rsp_valid = 1;
    dut_.mem_rsp_data = 0xABCD1234U;
    dut_.mem_rsp_fault = 0;
    dut_.eval();

    EXPECT_TRUE(dut_.mem_rsp_ready);
    EXPECT_TRUE(dut_.done);
    EXPECT_FALSE(dut_.bus_fault);
    EXPECT_EQ(kBothPorts, dut_.s_write_control);
    EXPECT_EQ(2U, dut_.s_write_index[0]);
    EXPECT_EQ(0x00102004U, dut_.s_write_data[0]);
    EXPECT_EQ(3U, dut_.s_write_index[1]);
    EXPECT_EQ(0x0000ABCDU, dut_.s_write_data[1]);

    Clock();
    dut_.mem_rsp_valid = 0;
    dut_.eval();
    EXPECT_FALSE(dut_.done);
    EXPECT_FALSE(dut_.mem_rsp_ready);
}

TEST_F(RtlMemStageTest, SaveSubWordStrobesAndFaultSuppression) {
    using isa::Operand;
    using namespace isa::instructions;

    // Save byte lane 2 of S5 to [S1 + 8] (inc_or_off == false -> off == 1).
    uint32_t const word = Encode(Save::Byte(Operand{Operand::Type::Scratch, 5}, Operand{Operand::Type::Scratch, 1}, 2U,
                                            Save::ImmediateType{8U}, /*inc_or_off=*/false));
    dut_.start = 1;
    dut_.decoded_op = Opcode(isa::Operator::Save);
    dut_.view = word;
    dut_.s_read_data[0] = 0x00103000U;
    dut_.s_read_data[1] = 0x000000A5U;
    dut_.mem_req_ready = 1;
    dut_.eval();

    EXPECT_TRUE(dut_.is_op);
    EXPECT_TRUE(dut_.accepted);
    EXPECT_TRUE(dut_.mem_req_valid);
    EXPECT_TRUE(dut_.mem_write);
    EXPECT_EQ(0x00103008U, dut_.mem_addr);
    EXPECT_EQ(0b0100U, dut_.mem_wstrb);
    EXPECT_EQ(0x00A50000U, dut_.mem_wdata);
    EXPECT_EQ(kBothPorts, dut_.s_read_control);
    EXPECT_EQ(1U, dut_.s_read_index[0]);
    EXPECT_EQ(5U, dut_.s_read_index[1]);

    Clock();
    dut_.start = 0;
    dut_.mem_req_ready = 0;

    // Faulting response raises bus_fault + done and suppresses scratch writes.
    dut_.mem_rsp_valid = 1;
    dut_.mem_rsp_fault = 1;
    dut_.eval();
    EXPECT_TRUE(dut_.done);
    EXPECT_TRUE(dut_.bus_fault);
    EXPECT_EQ(kNoPorts, dut_.s_write_control);

    Clock();
    dut_.mem_rsp_valid = 0;
    dut_.mem_rsp_fault = 0;
    dut_.eval();
    EXPECT_FALSE(dut_.done);
}

TEST_F(RtlMemStageTest, SwapPerformsReadThenWriteAndAbortsOnReadFault) {
    using isa::Operand;
    using namespace isa::instructions;

    uint32_t const word = Encode(Swap{Operand{Operand::Type::Scratch, 4}, Operand{Operand::Type::Scratch, 7}});

    // Successful two-beat swap.
    dut_.start = 1;
    dut_.decoded_op = Opcode(isa::Operator::Swap);
    dut_.view = word;
    dut_.s_read_data[0] = 0x00104000U;  // Sb (address)
    dut_.s_read_data[1] = 0x11223344U;  // Sa (value to store)
    dut_.mem_req_ready = 1;
    dut_.eval();
    EXPECT_TRUE(dut_.mem_req_valid);
    EXPECT_FALSE(dut_.mem_write);
    EXPECT_EQ(0x00104000U, dut_.mem_addr);
    EXPECT_EQ(7U, dut_.s_read_index[0]);
    EXPECT_EQ(4U, dut_.s_read_index[1]);

    Clock();
    dut_.start = 0;
    dut_.mem_req_ready = 0;

    // Read response succeeds -> must NOT complete yet; transitions to write request.
    dut_.mem_rsp_valid = 1;
    dut_.mem_rsp_data = 0xAABBCCDDU;
    dut_.mem_rsp_fault = 0;
    dut_.eval();
    EXPECT_FALSE(dut_.done);
    EXPECT_FALSE(dut_.bus_fault);
    Clock();
    dut_.mem_rsp_valid = 0;
    dut_.eval();

    // Write request uses latched address and wdata.
    EXPECT_TRUE(dut_.mem_req_valid);
    EXPECT_TRUE(dut_.mem_write);
    EXPECT_EQ(0x00104000U, dut_.mem_addr);
    EXPECT_EQ(0x11223344U, dut_.mem_wdata);
    EXPECT_EQ(0xFU, dut_.mem_wstrb);

    dut_.mem_req_ready = 1;
    Clock();
    dut_.mem_req_ready = 0;

    // Write response commits the latched old word to Sa.
    dut_.mem_rsp_valid = 1;
    dut_.mem_rsp_fault = 0;
    dut_.eval();
    EXPECT_TRUE(dut_.done);
    EXPECT_FALSE(dut_.bus_fault);
    EXPECT_EQ(kFirstPort, dut_.s_write_control);
    EXPECT_EQ(4U, dut_.s_write_index[0]);
    EXPECT_EQ(0xAABBCCDDU, dut_.s_write_data[0]);
    Clock();
    dut_.mem_rsp_valid = 0;

    // Second swap: faulting read aborts immediately without a write phase.
    dut_.start = 1;
    dut_.mem_req_ready = 1;
    Clock();
    dut_.start = 0;
    dut_.mem_req_ready = 0;

    dut_.mem_rsp_valid = 1;
    dut_.mem_rsp_fault = 1;
    dut_.eval();
    EXPECT_TRUE(dut_.done);
    EXPECT_TRUE(dut_.bus_fault);
    EXPECT_EQ(kNoPorts, dut_.s_write_control);
    Clock();
    dut_.mem_rsp_valid = 0;
    dut_.mem_rsp_fault = 0;
    dut_.eval();
    EXPECT_FALSE(dut_.mem_req_valid);
}

TEST_F(RtlMemStageTest, PushAndPullTransferRegistersInAscendingOrderAndCheckBounds) {
    using namespace isa::instructions;

    // Zero-mask PUSH is a 0-beat no-op (not launched).
    dut_.start = 1;
    dut_.decoded_op = Opcode(isa::Operator::Push);
    dut_.view = Encode(Push{isa::Immediate<16>{0x0000U}});
    dut_.eval();
    EXPECT_FALSE(dut_.is_op);
    EXPECT_FALSE(dut_.stack_fault);

    // Out-of-bounds PUSH sets stack_fault and does not launch.
    dut_.stack_current = dut_.stack_base + 4U;  // room for 1 word, pushing 2
    dut_.view = Encode(Push{isa::Immediate<16>{0x0005U}});
    dut_.eval();
    EXPECT_TRUE(dut_.stack_fault);
    EXPECT_FALSE(dut_.is_op);

    // Valid PUSH of registers S0, S2, S15 (3 words = 12 bytes).
    dut_.stack_current = 0x0010F000U;
    dut_.view = Encode(Push{isa::Immediate<16>{0x8005U}});
    dut_.eval();
    EXPECT_FALSE(dut_.stack_fault);
    EXPECT_TRUE(dut_.is_op);
    EXPECT_TRUE(dut_.accepted);
    EXPECT_FALSE(dut_.mem_req_valid);

    Clock();
    dut_.start = 0;

    std::array<uint8_t, 3> const regs{{0U, 2U, 15U}};
    std::array<uint32_t, 3> const values{{0x10101010U, 0x20202020U, 0xF0F0F0F0U}};
    uint32_t const expected_end = 0x0010F000U - 12U;

    for (size_t i = 0; i < regs.size(); ++i) {
        dut_.s_read_data[0] = values[i];
        dut_.eval();

        EXPECT_TRUE(dut_.mem_req_valid);
        EXPECT_TRUE(dut_.mem_write);
        EXPECT_EQ(expected_end + static_cast<uint32_t>(i * 4U), dut_.mem_addr);
        EXPECT_EQ(kFirstPort, dut_.s_read_control);
        EXPECT_EQ(regs[i], dut_.s_read_index[0]);
        EXPECT_EQ(values[i], dut_.mem_wdata);
        EXPECT_EQ(0xFU, dut_.mem_wstrb);

        dut_.mem_req_ready = 1;
        Clock();
        dut_.mem_req_ready = 0;

        dut_.mem_rsp_valid = 1;
        dut_.mem_rsp_fault = 0;
        dut_.eval();
        EXPECT_EQ(i == 2U, static_cast<bool>(dut_.done));
        EXPECT_EQ(i == 2U, static_cast<bool>(dut_.stack_current_we));
        if (i == 2U) {
            EXPECT_EQ(expected_end, dut_.stack_current_wdata);
        }
        Clock();
        dut_.mem_rsp_valid = 0;
    }

    // PULL those 3 words back, with a bus fault on the final beat.
    dut_.stack_current = expected_end;
    dut_.start = 1;
    dut_.decoded_op = Opcode(isa::Operator::Pull);
    dut_.view = Encode(Pull{isa::Immediate<16>{0x8005U}});
    dut_.eval();
    EXPECT_TRUE(dut_.is_op);
    EXPECT_TRUE(dut_.accepted);
    Clock();
    dut_.start = 0;

    for (size_t i = 0; i < regs.size(); ++i) {
        dut_.eval();
        EXPECT_TRUE(dut_.mem_req_valid);
        EXPECT_FALSE(dut_.mem_write);
        EXPECT_EQ(expected_end + static_cast<uint32_t>(i * 4U), dut_.mem_addr);

        dut_.mem_req_ready = 1;
        Clock();
        dut_.mem_req_ready = 0;

        dut_.mem_rsp_valid = 1;
        dut_.mem_rsp_data = values[i];
        dut_.mem_rsp_fault = (i == 2U) ? 1 : 0;
        dut_.eval();

        if (i < 2U) {
            EXPECT_FALSE(dut_.done);
            EXPECT_EQ(kFirstPort, dut_.s_write_control);
            EXPECT_EQ(regs[i], dut_.s_write_index[0]);
            EXPECT_EQ(values[i], dut_.s_write_data[0]);
        } else {
            EXPECT_TRUE(dut_.done);
            EXPECT_TRUE(dut_.bus_fault);
            EXPECT_TRUE(dut_.stack_current_we);
            EXPECT_EQ(0x0010F000U, dut_.stack_current_wdata);
            EXPECT_EQ(kNoPorts, dut_.s_write_control);
        }
        Clock();
        dut_.mem_rsp_valid = 0;
        dut_.mem_rsp_fault = 0;
    }
}

}  // namespace
