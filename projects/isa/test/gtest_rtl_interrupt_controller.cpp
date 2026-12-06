#include <cstddef>
#include <cstdint>
#include <cstring>

#include <gtest/gtest.h>

#include <Vinterrupt_controller.h>
#include <isa/cpu.hpp>

namespace {

/// Copies an architectural exception bitfield into the flat word the RTL sees.
uint32_t Encode(const isa::Exception& exception) {
    uint32_t word = 0U;
    std::memcpy(&word, &exception, sizeof(word));
    return word;
}

/// Decodes the RTL's flat exception word back into the bitfield for assertions.
isa::Exception Decode(uint32_t word) {
    isa::Exception exception{};
    std::memcpy(&exception, &word, sizeof(word));
    return exception;
}

/// Mode word layout is exception:0, privileged:1, nonprivileged:2.
uint32_t ModeWord(bool exception, bool privileged, bool nonprivileged) {
    isa::Mode mode;
    mode.exception = exception ? 1U : 0U;
    mode.privileged = privileged ? 1U : 0U;
    mode.nonprivileged = nonprivileged ? 1U : 0U;
    uint32_t word = 0U;
    std::memcpy(&word, &mode, sizeof(word));
    return word;
}

/// Vector-table word offset of a handler entry, matching GetHandler().
template <typename Member>
constexpr uint32_t VectorOffset(Member member) {
    return static_cast<uint32_t>(member / sizeof(isa::Address));
}

class RtlInterruptControllerTest : public ::testing::Test {
protected:
    Vinterrupt_controller dut_;

    void SetUp() override {
        dut_.reset = 1;
        dut_.consume = 0;
        DriveIdle();
        Clock();
        dut_.reset = 0;
        Clock();
    }

    /// Clears every input to the "no fault, no interrupt" state.
    void DriveIdle() {
        dut_.exception = 0U;
        dut_.exception_mask = 0xFFFFFFFFU;
        dut_.mode = ModeWord(false, false, true);
        dut_.external_pending = 0U;
        dut_.external_mask = 0xFFFFFFFFU;
        dut_.bus_fault = 0;
        dut_.instruction_fault = 0;
        dut_.arithmetic_fault = 0;
        dut_.stack_fault = 0;
        dut_.privilege_fault = 0;
        dut_.tripped = 0;
        dut_.external_irq = 0U;
        dut_.ticker_irq = 0;
        dut_.unmaskable_irq = 0;
        dut_.deferred_irq = 0;
    }

    /// One clock cycle. `consume` models S_DECODE advancing the IRQ pipeline.
    void Clock(bool consume = false) {
        dut_.clk = 0;
        dut_.consume = consume ? 1 : 0;
        dut_.eval();
        dut_.clk = 1;
        dut_.eval();
        dut_.clk = 0;
        dut_.eval();
    }

    /// Raises a level-sensitive one-bit input for one cycle, then drops it.
    template <typename T>
    void Pulse(T& input) {
        input = 1;
        Clock();
        input = 0;
        Clock();
    }

    uint32_t ExceptionWord() const {
        return dut_.exception_next;
    }

    isa::Exception ExceptionBits() const {
        return Decode(dut_.exception_next);
    }
};

TEST_F(RtlInterruptControllerTest, TickerFiresOnTheConsumeAfterTheEdge) {
    Pulse(dut_.ticker_irq);
    EXPECT_FALSE(ExceptionBits().ticker);

    Clock(/*consume=*/true);
    EXPECT_TRUE(ExceptionBits().ticker);
    EXPECT_EQ(VectorOffset(offsetof(isa::VectorTable, ticker_handler)), dut_.vector_index);

    Clock(/*consume=*/true);
    EXPECT_FALSE(ExceptionBits().ticker);
}

TEST_F(RtlInterruptControllerTest, TickerIsMaskable) {
    dut_.exception_mask = 0U;
    Pulse(dut_.ticker_irq);
    Clock(/*consume=*/true);
    EXPECT_EQ(0U, ExceptionWord());
}

TEST_F(RtlInterruptControllerTest, UnmaskableIgnoresTheExceptionMask) {
    dut_.exception_mask = 0U;
    Pulse(dut_.unmaskable_irq);
    Clock(/*consume=*/true);
    EXPECT_TRUE(ExceptionBits().unmaskable);
    EXPECT_EQ(VectorOffset(offsetof(isa::VectorTable, unmaskable_handler)), dut_.vector_index);
}

TEST_F(RtlInterruptControllerTest, DeferredNeedsTwoConsumes) {
    Pulse(dut_.deferred_irq);

    Clock(/*consume=*/true);
    EXPECT_FALSE(ExceptionBits().deferred);

    Clock(/*consume=*/true);
    EXPECT_TRUE(ExceptionBits().deferred);
    EXPECT_EQ(VectorOffset(offsetof(isa::VectorTable, deferred_handler)), dut_.vector_index);

    Clock(/*consume=*/true);
    EXPECT_FALSE(ExceptionBits().deferred);
}

TEST_F(RtlInterruptControllerTest, ExternalSelectsTheLowestEnabledSource) {
    dut_.external_pending = 0x00000014U;  // sources 2 and 4
    dut_.external_mask = 0xFFFFFFFFU;
    dut_.eval();
    EXPECT_TRUE(dut_.external_selected);
    EXPECT_EQ(2U, dut_.external_source);

    dut_.external_mask = 0x00000010U;  // mask off source 2
    dut_.eval();
    EXPECT_TRUE(dut_.external_selected);
    EXPECT_EQ(4U, dut_.external_source);

    dut_.external_mask = 0U;
    dut_.eval();
    EXPECT_FALSE(dut_.external_selected);
}

TEST_F(RtlInterruptControllerTest, ExternalIsOnlyLatchedWhenNoExceptionIsPending) {
    dut_.external_pending = 0x1U;
    dut_.eval();
    EXPECT_TRUE(dut_.external_selected);

    dut_.exception = Encode([] {
        isa::Exception exception{};
        exception.bus_fault = 1U;
        return exception;
    }());
    dut_.eval();
    EXPECT_FALSE(dut_.external_selected);
    EXPECT_TRUE(ExceptionBits().bus_fault);
}

TEST_F(RtlInterruptControllerTest, ExternalRisingEdgeIsReportedOnce) {
    dut_.external_irq = 0x1U;
    dut_.eval();
    EXPECT_EQ(0x1U, dut_.external_pending_set);

    Clock();
    dut_.eval();
    EXPECT_EQ(0U, dut_.external_pending_set);
}

TEST_F(RtlInterruptControllerTest, FaultLinesMapToExceptionBits) {
    const auto expect = [this](auto set_input, uint32_t bit) {
        DriveIdle();
        set_input();
        dut_.eval();
        EXPECT_EQ(bit, ExceptionWord() & bit);
    };

    expect([this] { dut_.bus_fault = 1; }, Encode([] {
               isa::Exception e{};
               e.bus_fault = 1U;
               return e;
           }()));
    expect([this] { dut_.instruction_fault = 1; }, Encode([] {
               isa::Exception e{};
               e.instruction_fault = 1U;
               return e;
           }()));
    expect([this] { dut_.arithmetic_fault = 1; }, Encode([] {
               isa::Exception e{};
               e.arithmetic_fault = 1U;
               return e;
           }()));
    expect([this] { dut_.stack_fault = 1; }, Encode([] {
               isa::Exception e{};
               e.stack_fault = 1U;
               return e;
           }()));
    expect([this] { dut_.privilege_fault = 1; }, Encode([] {
               isa::Exception e{};
               e.privilege_fault = 1U;
               return e;
           }()));
    expect([this] { dut_.tripped = 1; }, Encode([] {
               isa::Exception e{};
               e.tripped = 1U;
               return e;
           }()));
}

TEST_F(RtlInterruptControllerTest, NestedPromotesAFaultInsideAHandler) {
    dut_.mode = ModeWord(/*exception=*/true, /*privileged=*/true, /*nonprivileged=*/false);
    dut_.bus_fault = 1;
    dut_.eval();

    EXPECT_TRUE(ExceptionBits().nested);
    EXPECT_TRUE(ExceptionBits().bus_fault);
    EXPECT_EQ(VectorOffset(offsetof(isa::VectorTable, nested_handler)), dut_.vector_index);
}

TEST_F(RtlInterruptControllerTest, UnmaskableOutranksNested) {
    dut_.mode = ModeWord(/*exception=*/true, /*privileged=*/true, /*nonprivileged=*/false);
    Pulse(dut_.unmaskable_irq);
    Clock(/*consume=*/true);
    EXPECT_TRUE(ExceptionBits().unmaskable);
    EXPECT_EQ(VectorOffset(offsetof(isa::VectorTable, unmaskable_handler)), dut_.vector_index);
}

TEST_F(RtlInterruptControllerTest, HandlerPriorityFollowsTheLadder) {
    dut_.exception = Encode([] {
        isa::Exception exception{};
        exception.bus_fault = 1U;
        exception.stack_fault = 1U;
        return exception;
    }());
    dut_.eval();
    EXPECT_EQ(VectorOffset(offsetof(isa::VectorTable, bus_fault_handler)), dut_.vector_index);

    dut_.exception = Encode([] {
        isa::Exception exception{};
        exception.ticker = 1U;
        exception.privilege_fault = 1U;
        return exception;
    }());
    dut_.eval();
    EXPECT_EQ(VectorOffset(offsetof(isa::VectorTable, ticker_handler)), dut_.vector_index);
}

TEST_F(RtlInterruptControllerTest, ResetClearsPendingInterrupts) {
    Pulse(dut_.ticker_irq);

    dut_.reset = 1;
    Clock();
    dut_.reset = 0;
    Clock(/*consume=*/true);
    EXPECT_FALSE(ExceptionBits().ticker);
}

}  // namespace
