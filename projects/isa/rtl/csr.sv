// Control and status registers (SPECIAL_*).
//
// The array is written from a single combinational next-state vector so the
// processor can keep its per-state update rules while the storage and reset
// values live here. Reads are combinational and see the current value, which
// matches the nonblocking reads the FSM used to perform.
//
// Reset values mirror isa::Special: everything zero except the vector-table
// address, the mode (nonprivileged) and the exception mask (all enabled).
import isa::*;

module csr (
    input  logic clk,
    input  logic reset,

    // Next value for every SPECIAL_* word; ignored while reset is asserted.
    input  word_t next[SPECIAL_COUNT],

    // Current value, also exposed as the processor's `special` port.
    output word_t value[SPECIAL_COUNT]
);
    always_ff @(posedge clk) begin
        if (reset) begin
            for (int i = 0; i < SPECIAL_COUNT; i++) begin
                value[i] <= '0;
            end
            value[SPECIAL_VECTOR_TABLE_ADDRESS] <= DEFAULT_VECTOR_TABLE_ADDRESS;
            value[SPECIAL_MODE]                 <= MODE_RESET;
            value[SPECIAL_EXCEPTION_MASK]       <= '1;
        end else begin
            for (int i = 0; i < SPECIAL_COUNT; i++) begin
                value[i] <= next[i];
            end
        end
    end
endmodule
