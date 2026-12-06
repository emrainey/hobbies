// Interrupt controller: external pending/mask/source selection, the internal
// ticker/unmaskable/deferred latches, nested promotion, and the exception
// priority ladder.
//
// The datapath reports faults as named lines (bus, instruction, arithmetic,
// stack, privilege, tripped); this module maps them to the architectural
// exception word, applies the mask, and selects the handler. External interrupt
// sources stay in the architectural SPECIAL_EXTERNAL_PENDING register; this
// module only owns the edge detect and the selection logic.
//
// Timing contract (mirrors Processor::Cycle()):
//   * ticker/unmaskable are edge latched into `pending`, then moved to `fire` at
//     `consume` (S_DECODE), so they take effect on the next instruction.
//   * deferred is two-stage (`request -> pending -> fire`), so it takes effect
//     one instruction later.
//   * `consume` is asserted once per decoded instruction.
module interrupt_controller
    import isa::*;
(
    input  logic clk,
    input  logic reset,

    // One pulse per decoded instruction: advances the internal IRQ pipeline.
    input  logic consume,

    // Architectural state
    input  word_t exception,
    input  word_t exception_mask,
    input  mode_t mode,
    input  word_t external_pending,
    input  word_t external_mask,

    // Datapath fault report
    input  logic bus_fault,
    input  logic instruction_fault,
    input  logic arithmetic_fault,
    input  logic stack_fault,
    input  logic privilege_fault,
    input  logic tripped,

    // Injection
    input  logic [31:0] external_irq,
    input  logic        ticker_irq,
    input  logic        unmaskable_irq,
    input  logic        deferred_irq,

    // Results
    output word_t       exception_next,
    output logic [3:0]  vector_index,
    output logic        external_selected,
    output logic [4:0]  external_source,
    output logic [31:0] external_pending_set
);

    // Reset and unmaskable are the only bits the exception mask cannot clear.
    localparam word_t EXCEPTION_MASK_PRESERVED_BITS = 32'd3;

    // === External interrupt selection ===
    logic [31:0] external_pending_effective;
    logic        external_interrupt_pending;
    logic        external_found;
    logic [4:0]  external_source_sel;
    logic [31:0] external_irq_prev;

    always_comb begin
        external_pending_effective = external_pending | external_irq;
        external_interrupt_pending = ((external_pending_effective & external_mask) != 0) &&
                                     (mode.nonprivileged || mode.privileged);
        external_source_sel = 5'd0;
        external_found = 1'b0;
        for (int i = 0; i < 32; i++) begin
            if (!external_found &&
                ((external_pending_effective & external_mask & (32'd1 << i)) != 0)) begin
                external_source_sel = i[4:0];
                external_found = 1'b1;
            end
        end
    end

    assign external_source = external_source_sel;
    assign external_pending_set = external_irq & ~external_irq_prev;

    // === Internal interrupt latches ===
    logic ticker_pending, unmaskable_pending, deferred_pending, deferred_request;
    logic ticker_fire, unmaskable_fire, deferred_fire;
    logic ticker_irq_prev, unmaskable_irq_prev, deferred_irq_prev;

    always_ff @(posedge clk) begin
        if (reset) begin
            external_irq_prev   <= '0;
            ticker_pending      <= 1'b0;
            unmaskable_pending  <= 1'b0;
            deferred_pending    <= 1'b0;
            deferred_request    <= 1'b0;
            ticker_fire         <= 1'b0;
            unmaskable_fire     <= 1'b0;
            deferred_fire       <= 1'b0;
            ticker_irq_prev     <= 1'b0;
            unmaskable_irq_prev <= 1'b0;
            deferred_irq_prev   <= 1'b0;
        end else begin
            external_irq_prev   <= external_irq;
            ticker_irq_prev     <= ticker_irq;
            unmaskable_irq_prev <= unmaskable_irq;
            deferred_irq_prev   <= deferred_irq;

            if (ticker_irq && !ticker_irq_prev) begin
                ticker_pending <= 1'b1;
            end
            if (unmaskable_irq && !unmaskable_irq_prev) begin
                unmaskable_pending <= 1'b1;
            end
            if (deferred_irq && !deferred_irq_prev) begin
                deferred_request <= 1'b1;
            end

            if (consume) begin
                ticker_fire        <= ticker_pending;
                ticker_pending     <= 1'b0;
                unmaskable_fire    <= unmaskable_pending;
                unmaskable_pending <= 1'b0;
                deferred_fire      <= deferred_pending;
                deferred_pending   <= deferred_request;
                deferred_request   <= 1'b0;
            end
        end
    end

    // === Exception combination ===
    always_comb begin
        exception_next = exception;
        if (bus_fault) begin
            exception_next[EXCEPTION_BUS_FAULT] = 1'b1;
        end
        if (instruction_fault) begin
            exception_next[EXCEPTION_INSTRUCTION_FAULT] = 1'b1;
        end
        if (arithmetic_fault) begin
            exception_next[EXCEPTION_ARITHMETIC_FAULT] = 1'b1;
        end
        if (stack_fault) begin
            exception_next[EXCEPTION_STACK_FAULT] = 1'b1;
        end
        if (privilege_fault) begin
            exception_next[EXCEPTION_PRIVILEGE_FAULT] = 1'b1;
        end
        if (tripped) begin
            exception_next[EXCEPTION_TRIPPED] = 1'b1;
        end

        // External is only latched when no exception is already pending (Cycle()).
        if (external_interrupt_pending && (exception == '0)) begin
            exception_next[EXCEPTION_EXTERNAL] = 1'b1;
        end
        if (unmaskable_fire) begin
            exception_next[EXCEPTION_UNMASKABLE] = 1'b1;
        end
        if (deferred_fire) begin
            exception_next[EXCEPTION_DEFERRED] = 1'b1;
        end
        if (ticker_fire) begin
            exception_next[EXCEPTION_TICKER] = 1'b1;
        end

        // A fault while already in an exception handler is nested. Nested has
        // priority just below unmaskable.
        if (mode.exception && (exception_next != '0)) begin
            exception_next[EXCEPTION_NESTED] = 1'b1;
        end

        exception_next = exception_next & (exception_mask | EXCEPTION_MASK_PRESERVED_BITS);
    end

    // === Handler selection (mirrors Processor::GetHandler) ===
    always_comb begin
        if (exception_next[EXCEPTION_UNMASKABLE]) begin
            vector_index = VECTOR_UNMASKABLE_HANDLER;
        end else if (exception_next[EXCEPTION_NESTED]) begin
            vector_index = VECTOR_NESTED_HANDLER;
        end else if (exception_next[EXCEPTION_BUS_FAULT]) begin
            vector_index = VECTOR_BUS_FAULT_HANDLER;
        end else if (exception_next[EXCEPTION_INSTRUCTION_FAULT]) begin
            vector_index = VECTOR_INSTRUCTION_FAULT_HANDLER;
        end else if (exception_next[EXCEPTION_ARITHMETIC_FAULT]) begin
            vector_index = VECTOR_ARITHMETIC_FAULT_HANDLER;
        end else if (exception_next[EXCEPTION_STACK_FAULT]) begin
            vector_index = VECTOR_STACK_FAULT_HANDLER;
        end else if (exception_next[EXCEPTION_TRIPPED]) begin
            vector_index = VECTOR_TRIPPED_HANDLER;
        end else if (exception_next[EXCEPTION_SYSTEM_CALL]) begin
            vector_index = VECTOR_SYSTEM_CALL_HANDLER;
        end else if (exception_next[EXCEPTION_DEFERRED]) begin
            vector_index = VECTOR_DEFERRED_HANDLER;
        end else if (exception_next[EXCEPTION_TICKER]) begin
            vector_index = VECTOR_TICKER_HANDLER;
        end else if (exception_next[EXCEPTION_PRIVILEGE_FAULT]) begin
            vector_index = VECTOR_PRIVILEGE_HANDLER;
        end else begin
            // External is fetched through the external handler table, not a
            // vector slot; the fallback only keeps vector_index defined.
            vector_index = VECTOR_INSTRUCTION_FAULT_HANDLER;
        end
    end

    // The external handler is fetched through the external handler table rather
    // than a vector slot. The bit is reported directly so the commit stage keeps
    // its existing precedence over the vector ladder.
    assign external_selected = exception_next[EXCEPTION_EXTERNAL];

endmodule
