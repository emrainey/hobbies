// Processor top: reset/vector-table boot, register-file and integer ALU
// instructions, bitwise operations, and variable-latency LOAD.
//
// Fetch, decode (operand read) and commit are separate states. Reset boot lives
// in `boot.sv`, data-memory transactions (`load`/`save`/`swap`/`push`/`pull`)
// live in `mem_stage.sv`, scratch and evaluation state live in `regfile.sv`,
// and special registers live in `csr.sv`.
//
// Fetch, decode and commit are serialized. Bus requests use a decoupled
// request/response handshake: request fields remain stable until accepted, and the
// processor waits for a response before advancing. Memory latency is unbounded by
// the RTL; a system may report a timeout as a fault response.
//
// `unsupported` pulses at the commit edge when the fetched instruction cannot be
// executed: a defined opcode this milestone has not reached, or an undefined one.
// M0 retired those silently, which makes an accidentally out-of-scope instruction
// look like a state mismatch; the harness asserts this stays low. Successive
// milestones shrink the set until only undefined opcodes remain, which are an
// `instruction_fault` rather than "not implemented" (M8).
//
// An instruction with no implementation behind it still retires and advances the
// program address, so the harness keeps making progress; its architectural effect
// is simply not modelled yet.
//
// Contract recap (docs/rtl_roadmap.md):
//   * one `retire` pulse per consumed instruction, including a faulting fetch,
//   * the unified word-bus handshake,
//   * reset boot from the vector table, matching Processor::Reset(),
//   * architectural state readable by the lockstep harness.
//
// Request and response handshakes occur on rising edges when valid and ready are
// both high. A response may arrive any number of cycles after its request.
/* verilator lint_off UNOPTFLAT */

// Non-architectural debug state.
typedef struct packed {
    logic [31:0] external_pending;
    logic [4:0]  last_exception_type;
} debug_t;

module processor
    import isa::*;
    import fp_pkg::*;
(
    input  logic clk,
    input  logic reset,

    // Unified word bus
    output logic       mem_req_valid,
    input  logic       mem_req_ready,
    output logic       mem_write,
    output address_t   mem_addr,
    output word_t                  mem_wdata,
    output logic [WORD_BYTES-1:0]  mem_wstrb,
    input  logic                   mem_rsp_valid,
    output logic                   mem_rsp_ready,
    input  word_t                  mem_rsp_data,
    input  logic                   mem_rsp_fault,

    // External interrupt injection (one bit per source)
    input  word_t                  external_irq,

    // Internal interrupt injection (rising-edge triggered, one instruction later)
    input  logic ticker_irq,
    input  logic unmaskable_irq,
    input  logic deferred_irq,

    // Special registers (SPECIAL_*), owned by u_special and exposed for the lockstep
    // harness (scratch and evaluation live in `u_scratch`/`u_evaluation` and are
    // read hierarchically)
    output word_t      special[SPECIAL_COUNT],

    // Commit handshake
    output logic retire,
    output logic halted,
    output logic booted,

    // Debug (non-architectural)
    output debug_t dbg,

    // Set at the commit edge when the instruction is not implemented yet
    output logic unsupported
);

    // The vector table location (DEFAULT_VECTOR_TABLE_ADDRESS) comes from the isa package.

    // Special-register word indices (SPECIAL_*) come from the generated isa package,
    // which the C++ model binds to its own field offsets with static_asserts.

    // Mode register layout (mode_t) and MODE_RESET come from the generated isa
    // package; packed structs list the most significant field first, the reverse
    // of the C++ bitfield order (isa::Mode allocates from bit 0).

    // Vector-table word offsets (BOOT_*) come from the isa package.

    typedef enum logic [4:0] {
        S_BOOT,
        S_FETCH_REQUEST,
        S_FETCH_RESPONSE,
        S_DECODE,
        S_COMMIT,
        S_MEM,
        S_BACK_RESPONSE,
        S_CALL_RESPONSE,
        S_VECTOR_REQUEST,
        S_VECTOR_RESPONSE,
        S_HALTED
    } state_e;

    state_e     state;
    logic       cond_pass;
    logic [3:0] vector_index;

    // Reset vector-table boot controller (owns the 5-word boot sequence).
    logic                     boot_req_valid;
    address_t                 boot_mem_addr;
    logic                     boot_rsp_ready;
    logic [SPECIAL_COUNT-1:0] boot_csr_we;
    word_t                    boot_csr_wdata;
    logic                     boot_done;

    boot u_boot (
        .clk          (clk),
        .reset        (reset),
        .mem_req_valid(boot_req_valid),
        .mem_req_ready(mem_req_ready),
        .mem_addr     (boot_mem_addr),
        .mem_rsp_valid(mem_rsp_valid),
        .mem_rsp_ready(boot_rsp_ready),
        .mem_rsp_data (mem_rsp_data),
        .mem_rsp_fault(mem_rsp_fault),
        .csr_we       (boot_csr_we),
        .csr_wdata    (boot_csr_wdata),
        .done         (boot_done),
        .booted       (booted)
    );

    // The instruction latched after a fetch response, and whether that response faulted.
    // A failed fetch is replayed as a noop, matching the Cycle() fetch fallback
    // (source/cpu.cpp:296-299).
    word_t instruction;
    logic  fetch_fault;

    // The instruction viewed as any of the generated formats, and the effective
    // operation from the shared combinational decoder.
    instruction_t view;
    op_e          decoded_op;
    logic         decoded_valid;

    always_comb view = instruction;

    decoder u_decoder (
        .instruction(instruction),
        .op(decoded_op),
        .valid(decoded_valid)
    );

    // What `copy Sd, Ss : Ee` writes: ComparisonEvaluation{false, true, false, false}
    // (isa::ComparisonEvaluation, include/isa/types.hpp).
    function automatic byte_t comparison_equal();
        evaluation_t e;
        e = '0;
        e.comparison.type_ = EVAL_TYPE_COMPARISON;
        e.comparison.equal = 1'b1;
        return e.raw;
    endfunction
    localparam byte_t EVAL_COMPARISON_EQUAL = comparison_equal();

    // Manual constants (not part of the generated isa package).
    localparam word_t MODE_EXCEPTION = word_t'(3);

    // Privileged instructions (mirrors isa::IsPrivilegedInstruction).
    function automatic logic is_privileged_op(op_e code);
        return (code == OP_HALT) || (code == OP_TRIP);
    endfunction

    // The opcodes this milestone executes. Extending this function and the S_COMMIT
    // case below is what makes a milestone land.
    function automatic logic is_implemented(op_e code);
        case (code)
            OP_NONE, OP_COPY, OP_MOVE, OP_MOVE_IMMEDIATE, OP_ZERO, OP_LOAD, OP_SAVE, OP_HALT,
            OP_LEAP, OP_BACK, OP_GROW, OP_FALL, OP_PUSH, OP_PULL, OP_CALL, OP_TRIP: return 1'b1;
            OP_FLOATING_ABS: return 1'b1;
            OP_FLOATING_NEGATE: return 1'b1;
            OP_FLOATING_FLOOR: return 1'b1;
            OP_FLOATING_CEIL: return 1'b1;
            OP_FLOATING_FRACTIONAL: return 1'b1;
            OP_FLOATING_CONVERT: return 1'b1;
            OP_FLOATING_ADDITION: return 1'b1;
            OP_FLOATING_SUBTRACTION: return 1'b1;
            OP_FLOATING_MULTIPLICATION: return 1'b1;
            OP_FLOATING_DIVISION: return 1'b1;
            OP_SWAP, OP_COMPLEMENT, OP_RSH, OP_ASR, OP_LSH, OP_ROTATE, OP_COUNT1S, OP_COUNT_L0S,
            OP_NOT, OP_SET_BIT, OP_CLEAR_BIT, OP_TOGGLE_BIT, OP_REVERSE: return 1'b1;
            OP_AND, OP_OR, OP_XOR, OP_COMPARE: return 1'b1;
            OP_ADDITION, OP_SUBTRACT, OP_MULTIPLY, OP_DIVIDE, OP_MODULO, OP_NEGATE, OP_EXTEND: return 1'b1;
            default: return 1'b0;
        endcase
    endfunction

    // A defined opcode that this milestone can execute.
    logic supported_op;
    assign supported_op = decoded_valid && is_implemented(decoded_op);

    // Data-memory stage signals (driven by u_mem below).
    logic             mem_is_op;
    logic             mem_accepted;
    logic             mem_done;
    logic             mem_encoding_valid;
    logic             mem_stack_fault;
    logic             mem_bus_fault;
    logic             mem_stack_current_we;
    address_t         mem_stack_current_wdata;
    scratch_control_t mem_s_read_control;
    scratch_index_t   mem_s_read_index[0:1];
    scratch_control_t mem_s_write_control;
    scratch_index_t   mem_s_write_index[0:1];
    word_t            mem_s_write_data[0:1];
    logic             mem_stage_req_valid;
    logic             mem_stage_write;
    address_t         mem_stage_addr;
    word_t                 mem_stage_wdata;
    logic [WORD_BYTES-1:0] mem_stage_wstrb;
    logic             mem_stage_rsp_ready;

    always_comb begin
        mem_req_valid = !reset && ( ((state == S_BOOT) && boot_req_valid) ||
                                    (state == S_FETCH_REQUEST) ||
                                    (state == S_VECTOR_REQUEST) ||
                                    ((state == S_COMMIT || state == S_MEM) && mem_stage_req_valid) ||
                                    (state == S_COMMIT && commit_valid && decoded_op == OP_BACK && view.back.zero) ||
                                    (state == S_COMMIT && commit_valid && decoded_op == OP_CALL && cond_pass) );
        mem_rsp_ready = !reset && ( ((state == S_BOOT) && boot_rsp_ready) ||
                                    (state == S_FETCH_RESPONSE) ||
                                    (state == S_VECTOR_RESPONSE) ||
                                    ((state == S_MEM) && mem_stage_rsp_ready) ||
                                    (state == S_BACK_RESPONSE) ||
                                    (state == S_CALL_RESPONSE) );
        mem_write = 1'b0;
        mem_wdata = '0;
        mem_wstrb = '0;

        if ((state == S_COMMIT && mem_is_op) || (state == S_MEM)) begin
            mem_write = mem_stage_write;
            mem_wdata = mem_stage_wdata;
            mem_wstrb = mem_stage_wstrb;
        end

        if (state == S_BOOT) begin
            mem_addr = boot_mem_addr;
        end else if (state == S_FETCH_REQUEST) begin
            mem_addr = special[SPECIAL_PROGRAM_ADDRESS];
        end else if (state == S_VECTOR_REQUEST) begin
            if (external_fetch_state == 2'd1)
                mem_addr = special[SPECIAL_VECTOR_TABLE_ADDRESS] + (address_t'(VECTOR_EXTERNAL_HANDLER_TABLE) << WORD_BYTES_SHIFT);
            else if (external_fetch_state == 2'd2)
                mem_addr = external_table_base + (address_t'(special[SPECIAL_EXTERNAL_SOURCE]) << WORD_BYTES_SHIFT);
            else
                mem_addr = special[SPECIAL_VECTOR_TABLE_ADDRESS] + (address_t'(vector_index) << WORD_BYTES_SHIFT);
        end else if ((state == S_COMMIT && mem_is_op) || (state == S_MEM)) begin
            mem_addr = mem_stage_addr;
        end else if (state == S_COMMIT && commit_valid && decoded_op == OP_BACK && view.back.zero) begin
            mem_addr = special[SPECIAL_VECTOR_TABLE_ADDRESS] + (address_t'(VECTOR_SAFE_HANDLER) << WORD_BYTES_SHIFT);
        end else if (state == S_COMMIT && commit_valid && decoded_op == OP_CALL && cond_pass) begin
            mem_addr = special[SPECIAL_VECTOR_TABLE_ADDRESS] + (address_t'(VECTOR_SYSTEM_CALL_HANDLER) << WORD_BYTES_SHIFT);
        end else begin
            mem_addr = '0;
        end
    end


    // The register files. Reads are combinational from the instruction; writes land
    // at the S_COMMIT edge. A same-index double write resolves to port 0.
    scratch_control_t    s_read_control, s_write_control;
    scratch_index_t      s_read_index[0:1], s_write_index[0:1];
    word_t               s_read_data[0:1], s_write_data[0:1];
    logic [SCRATCH_COUNT-1:0] s_clear;
    evaluation_control_t e_read_control, e_write_control;
    evaluation_index_t   e_read_index[0:1], e_write_index[0:1];
    byte_t               e_read_data[0:1], e_write_data[0:1];
    logic [EVAL_COUNT-1:0]    e_clear;

    // Stage 1 of M11: floating-point absolute value (combinational).
    logic [WORD_SIZE-1:0] fp_abs_result;
    fp_abs u_fp_abs (
        .in (s_read_data[0]),
        .out(fp_abs_result)
    );

    // Stage 2 of M11: floating-point negation (combinational).
    logic [WORD_SIZE-1:0] fp_neg_result;
    fp_neg u_fp_neg (
        .in (s_read_data[0]),
        .out(fp_neg_result)
    );

    // Stage 3 of M11: floor, ceil, fractional, convert (combinational).
    logic [WORD_SIZE-1:0] fp_floor_result;
    fp_floor u_fp_floor (
        .in (s_read_data[0]),
        .out(fp_floor_result)
    );

    logic [WORD_SIZE-1:0] fp_ceil_result;
    fp_ceil u_fp_ceil (
        .in (s_read_data[0]),
        .out(fp_ceil_result)
    );

    logic [WORD_SIZE-1:0] fp_fractional_result;
    fp_fractional u_fp_fractional (
        .in (s_read_data[0]),
        .out(fp_fractional_result)
    );

    logic [WORD_SIZE-1:0] fp_convert_result;
    fp_convert u_fp_convert (
        .in (s_read_data[0]),
        .dir(view.float_unary.dir),
        .out(fp_convert_result)
    );

    // Stage 4 of M11: floating-point addition (combinational).
    logic [WORD_SIZE-1:0] fp_add_result;
    logic fp_add_inexact, fp_add_rounded, fp_add_subnormal, fp_add_underflow;
    fp_add u_fp_add (
        .a         (s_read_data[0]),
        .b         (s_read_data[1]),
        .result    (fp_add_result),
        .inexact   (fp_add_inexact),
        .rounded   (fp_add_rounded),
        .subnormal (fp_add_subnormal),
        .underflow (fp_add_underflow)
    );

    logic [WORD_SIZE-1:0] fp_sub_result;
    logic fp_sub_inexact, fp_sub_rounded, fp_sub_subnormal, fp_sub_underflow;
    fp_sub u_fp_sub (
        .a         (s_read_data[0]),
        .b         (s_read_data[1]),
        .result    (fp_sub_result),
        .inexact   (fp_sub_inexact),
        .rounded   (fp_sub_rounded),
        .subnormal (fp_sub_subnormal),
        .underflow (fp_sub_underflow)
    );

    logic [WORD_SIZE-1:0] fp_mul_result;
    logic fp_mul_inexact, fp_mul_rounded, fp_mul_subnormal, fp_mul_underflow;
    fp_mul u_fp_mul (
        .a         (s_read_data[0]),
        .b         (s_read_data[1]),
        .result    (fp_mul_result),
        .inexact   (fp_mul_inexact),
        .rounded   (fp_mul_rounded),
        .subnormal (fp_mul_subnormal),
        .underflow (fp_mul_underflow)
    );

    // Interrupt sources, nested promotion and the handler ladder live in
    // u_interrupts; see the instantiation after the datapath fault report.

    // Floating division by a value whose magnitude is below FLT_EPSILON raises
    // an instruction fault (matches C++).
    /* verilator lint_off UNOPTFLAT */
    logic fp_divisor_too_small;
    always_comb begin
        real absv;
        absv = 0.0;
        fp_divisor_too_small = 1'b0;
        if (decoded_op == OP_FLOATING_DIVISION) begin
            absv = binary32_to_real(s_read_data[1]);
            if (absv < 0.0) absv = -absv;
            if (absv < FP_EPSILON) fp_divisor_too_small = 1'b1;
        end
    end
    /* verilator lint_on UNOPTFLAT */

    logic [WORD_SIZE-1:0] fp_div_result;
    logic fp_div_inexact, fp_div_rounded, fp_div_subnormal, fp_div_underflow;
    fp_div u_fp_div (
        .a         (s_read_data[0]),
        .b         (s_read_data[1]),
        .result    (fp_div_result),
        .inexact   (fp_div_inexact),
        .rounded   (fp_div_rounded),
        .subnormal (fp_div_subnormal),
        .underflow (fp_div_underflow)
    );

    register_file u_scratch (
        .clock(clk), .reset(reset), .clear_mask(s_clear),
        .write_control(s_write_control), .write_index(s_write_index), .write_data(s_write_data),
        .read_control(s_read_control), .read_index(s_read_index), .read_data(s_read_data)
    );

    evaluation_file u_evaluation (
        .clock(clk), .reset(reset), .clear_mask(e_clear),
        .write_control(e_write_control), .write_index(e_write_index), .write_data(e_write_data),
        .read_control(e_read_control), .read_index(e_read_index), .read_data(e_read_data)
    );

    // Control and status registers (SPECIAL_*): storage and reset live in u_special,
    // driven from the combinational next-state vector below.
    word_t special_next[SPECIAL_COUNT];

    csr u_special (
        .clk  (clk),
        .reset(reset),
        .next (special_next),
        .value(special)
    );

    // Bitwise operations: the one-source forms (bitwise1) carry a shift or bit index,
    // the two-source forms (binary) read a second scratch register.
    logic is_bitwise2, is_bitwise1;
    always_comb begin
        is_bitwise2 = (decoded_op == OP_AND) || (decoded_op == OP_OR) || (decoded_op == OP_XOR);
        case (decoded_op)
            OP_COMPLEMENT, OP_RSH, OP_ASR, OP_LSH, OP_ROTATE, OP_COUNT1S, OP_COUNT_L0S,
            OP_NOT, OP_SET_BIT, OP_CLEAR_BIT, OP_TOGGLE_BIT, OP_REVERSE: is_bitwise1 = 1'b1;
            default: is_bitwise1 = 1'b0;
        endcase
    end

    word_t blu_a, blu_b, blu_result;
    byte_t blu_evaluation;
    /* verilator lint_off UNUSEDSIGNAL */
    logic  blu_valid;  // the same verdict as blu_fault, which is decoded without the data path
    /* verilator lint_on UNUSEDSIGNAL */

    assign blu_a = s_read_data[0];
    assign blu_b = is_bitwise2 ? s_read_data[1] : word_t'(view.bitwise1.shift);

    bitwise_logic_unit u_blu (
        .opcode(decoded_op), .a(blu_a), .b(blu_b),
        .result(blu_result), .evaluation(blu_evaluation), .valid(blu_valid)
    );

    // An invalid bitwise operation (REVERSE wider than a word) is an instruction fault,
    // whose handler is M8; until then it is reported like an unexecutable opcode and
    // writes nothing. It is decoded from the instruction alone, because the unit's own
    // `valid` sits on the operand data path and would close a loop through the
    // register file's write-before-read forwarding.
    logic blu_fault;
    assign blu_fault = (decoded_op == OP_REVERSE) && (view.bitwise1.shift > 2);

    // The arithmetic operations (add, sub, mul, div, mod, neg, sext/zext). Their
    // operands are read in S_DECODE and held in registers, so the unit's fault (a zero
    // divisor, a bad size) does not depend on the register file in the commit cycle.
    // The three formats share the size field but place `sign`, `sat`, `cond` and
    // `eval` differently, so each is picked out by operation.
    logic is_alu, is_alu_binary, is_extend, is_negate;
    always_comb begin
        is_alu_binary = decoded_op == OP_ADDITION || decoded_op == OP_SUBTRACT || decoded_op == OP_MULTIPLY
                        || decoded_op == OP_DIVIDE || decoded_op == OP_MODULO;
        is_negate     = decoded_op == OP_NEGATE;
        is_extend     = decoded_op == OP_EXTEND;
        is_alu        = is_alu_binary || is_negate || is_extend;
    end

    word_t op_a, op_b;  // the operands latched at the end of S_DECODE

    logic alu_sign, alu_sat, alu_cond;
    evaluation_index_t alu_eval_index;
    scratch_index_t alu_dst;
    always_comb begin
        alu_sign       = 1'b0;
        alu_sat        = 1'b0;
        alu_cond       = 1'b0;
        alu_eval_index = view.arithmetic.eval;
        alu_dst        = view.arithmetic.dst;
        if (is_alu_binary) begin
            alu_sign       = view.arithmetic.sign;
            alu_sat        = view.arithmetic.sat;
            alu_cond       = view.arithmetic.cond;
        end else if (is_negate) begin
            alu_sat        = view.negate.sat;
            alu_cond       = view.negate.cond;
            alu_eval_index = view.negate.eval;
            alu_dst        = view.negate.dst;
        end else begin
            alu_sign       = view.extend.sign;
            alu_cond       = view.extend.cond;
            alu_eval_index = view.extend.eval;
            alu_dst        = view.extend.dst;
        end
    end

    word_t       alu_result;
    evaluation_t alu_eva;
    logic        alu_fault_raw;
    /* verilator lint_off UNUSEDSIGNAL */
    logic        alu_valid;  // is_alu already says whether the unit executes this opcode
    /* verilator lint_on UNUSEDSIGNAL */

    alu u_alu (
        .op(decoded_op), .size(view.arithmetic.size), .sign(alu_sign), .sat(alu_sat),
        .a(op_a), .b(op_b),
        .result(alu_result), .eva(alu_eva), .fault(alu_fault_raw), .valid(alu_valid)
    );

    logic alu_fault;
    assign alu_fault = is_alu && alu_fault_raw;

    // The instruction writes only the low `size` bits of the destination (extend writes
    // the whole word), so the old destination, read at commit, supplies the rest.
    word_t alu_mask, alu_write_data;
    always_comb begin
        case (view.arithmetic.size)
            SIZE_BYTE: alu_mask = 32'h0000_00FF;
            SIZE_HALF: alu_mask = 32'h0000_FFFF;
            default:   alu_mask = 32'hFFFF_FFFF;
        endcase
        if (is_extend) begin
            alu_mask = 32'hFFFF_FFFF;
        end
        alu_write_data = (s_read_data[0] & ~alu_mask) | (alu_result & alu_mask);
    end

    evaluation_t comp_eval;
    always_comb begin
        comp_eval = '0;
        comp_eval.comparison.type_ = EVAL_TYPE_COMPARISON;
        if (view.compare.signed_) begin
            if ($signed(s_read_data[0]) == $signed(s_read_data[1])) comp_eval.comparison.equal = 1'b1;
            if ($signed(s_read_data[0]) <  $signed(s_read_data[1])) comp_eval.comparison.less_than = 1'b1;
            if ($signed(s_read_data[0]) >  $signed(s_read_data[1])) comp_eval.comparison.greater_than = 1'b1;
            if ($signed(s_read_data[0]) != $signed(s_read_data[1])) comp_eval.comparison.not_equal = 1'b1;
        end else begin
            if (s_read_data[0] == s_read_data[1]) comp_eval.comparison.equal = 1'b1;
            if (s_read_data[0] <  s_read_data[1]) comp_eval.comparison.less_than = 1'b1;
            if (s_read_data[0] >  s_read_data[1]) comp_eval.comparison.greater_than = 1'b1;
            if (s_read_data[0] != s_read_data[1]) comp_eval.comparison.not_equal = 1'b1;
        end
    end

    // Leap helpers (register form). Immediate form is handled separately.
    logic leap_is_immediate;
    assign leap_is_immediate = view.leap_immediate.immediate;

    logic signed [WORD_SIZE*2-1:0] leap_byte_offset;
    assign leap_byte_offset = $signed({{(WORD_SIZE*2 - IMM10_W){view.leap.imm[IMM10_W-1]}}, view.leap.imm}) *
                              $signed(long_t'(WORD_BYTES));

    word_t leap_imm_target;
    assign leap_imm_target = {view.leap_immediate.imm, {WORD_BYTES_SHIFT{1'b0}}};

    word_t leap_base;
    assign leap_base = s_read_data[0];

    logic leap_overflow;
    always_comb begin
        leap_overflow = 1'b0;
        if (decoded_op == OP_LEAP && !leap_is_immediate && cond_pass) begin
            if (leap_byte_offset > 0) begin
                if (leap_base > word_t'('1) - word_t'(leap_byte_offset))
                    leap_overflow = 1'b1;
            end else if (leap_byte_offset < 0) begin
                if (leap_base < (word_t'(0) - word_t'(leap_byte_offset)))
                    leap_overflow = 1'b1;
            end
        end
    end

    word_t leap_target;
    always_comb begin
        if (leap_byte_offset > 0)
            leap_target = leap_base + word_t'(leap_byte_offset);
        else if (leap_byte_offset < 0)
            leap_target = leap_base - (word_t'(0) - word_t'(leap_byte_offset));
        else
            leap_target = leap_base;
    end

    long_t grow_fall_next64;
    logic  stack_fault_this;
    always_comb begin
        grow_fall_next64 = '0;
        stack_fault_this = 1'b0;
        if ((decoded_op == OP_GROW || decoded_op == OP_FALL) && cond_pass) begin
            if (decoded_op == OP_GROW)
                grow_fall_next64 = long_t'(special[SPECIAL_STACK_CURRENT]) - (long_t'(view.frame.imm) * long_t'(WORD_BYTES));
            else
                grow_fall_next64 = long_t'(special[SPECIAL_STACK_CURRENT]) + (long_t'(view.frame.imm) * long_t'(WORD_BYTES));
            if (grow_fall_next64 < long_t'(special[SPECIAL_STACK_BASE]) || grow_fall_next64 > long_t'(special[SPECIAL_STACK_LIMIT]))
                stack_fault_this = 1'b1;
        end
    end

    // External interrupt table fetch state.
    address_t   external_table_base;
    logic [1:0] external_fetch_state;

    logic commit_valid;
    assign commit_valid = (state == S_COMMIT) && !fetch_fault && supported_op && !blu_fault && !alu_fault &&
                          ((decoded_op != OP_LOAD && decoded_op != OP_SAVE) || mem_encoding_valid);

    mem_stage u_mem (
        .clk                (clk),
        .reset              (reset),
        .start              (commit_valid),
        .decoded_op         (decoded_op),
        .view               (view),
        .is_op              (mem_is_op),
        .accepted           (mem_accepted),
        .done               (mem_done),
        .encoding_valid     (mem_encoding_valid),
        .stack_fault        (mem_stack_fault),
        .bus_fault          (mem_bus_fault),
        .program_address    (special[SPECIAL_PROGRAM_ADDRESS]),
        .stack_base         (special[SPECIAL_STACK_BASE]),
        .stack_current      (special[SPECIAL_STACK_CURRENT]),
        .stack_limit        (special[SPECIAL_STACK_LIMIT]),
        .stack_current_we   (mem_stack_current_we),
        .stack_current_wdata(mem_stack_current_wdata),
        .s_read_control     (mem_s_read_control),
        .s_read_index       (mem_s_read_index),
        .s_read_data        (s_read_data),
        .s_write_control    (mem_s_write_control),
        .s_write_index      (mem_s_write_index),
        .s_write_data       (mem_s_write_data),
        .mem_req_valid      (mem_stage_req_valid),
        .mem_req_ready      (mem_req_ready),
        .mem_write          (mem_stage_write),
        .mem_addr           (mem_stage_addr),
        .mem_wdata          (mem_stage_wdata),
        .mem_wstrb          (mem_stage_wstrb),
        .mem_rsp_valid      (mem_rsp_valid),
        .mem_rsp_ready      (mem_stage_rsp_ready),
        .mem_rsp_data       (mem_rsp_data),
        .mem_rsp_fault      (mem_rsp_fault)
    );

    logic control_transferred;
    always_comb begin
        control_transferred = 1'b0;
        if (decoded_op == OP_LEAP) begin
            if (leap_is_immediate)
                control_transferred = 1'b1;
            else if (cond_pass)
                control_transferred = 1'b1;
        end else if (decoded_op == OP_BACK) begin
            control_transferred = 1'b1;
        end
    end

    // An instruction fault: an undefined opcode or an invalid operation. Nothing is
    // written, and the exception below redirects the program address like Cycle().
    logic instruction_fault;
    assign instruction_fault = (state == S_COMMIT) && !fetch_fault &&
                               (!decoded_valid || blu_fault ||
                                ((decoded_op == OP_LOAD || decoded_op == OP_SAVE) && !mem_encoding_valid));

    // Datapath fault report consumed by the interrupt controller.
    logic fault_bus;
    logic fault_instruction;
    logic fault_arithmetic;
    logic fault_stack;
    logic fault_privilege;
    logic fault_tripped;

    assign fault_bus = mem_bus_fault ||
                       (decoded_op == OP_LEAP && !leap_is_immediate && cond_pass && leap_overflow);
    assign fault_instruction = instruction_fault || (alu_fault && !alu_eva.arithmetic.undefined);
    assign fault_arithmetic = (alu_fault && alu_eva.arithmetic.undefined) ||
                              (decoded_op == OP_FLOATING_DIVISION && fp_divisor_too_small);
    assign fault_stack = ((decoded_op == OP_GROW || decoded_op == OP_FALL) && cond_pass && stack_fault_this) ||
                         mem_stack_fault;
    assign fault_privilege = is_privileged_op(decoded_op) &&
                             mode_t'(special[SPECIAL_MODE]).nonprivileged;
    assign fault_tripped = decoded_op == OP_TRIP && cond_pass &&
                           !mode_t'(special[SPECIAL_MODE]).nonprivileged;

    // The exception state after this commit; any set bit redirects through the table.
    word_t exception_next;
    logic [3:0] exception_vector_index;
    logic [4:0] external_source_sel;
    word_t external_pending_set;
    logic external_selected;

    /* verilator lint_off UNOPTFLAT */
    interrupt_controller u_interrupts (
        .clk                   (clk),
        .reset                 (reset),
        .consume               (state == S_DECODE),
        .exception             (special[SPECIAL_EXCEPTION]),
        .exception_mask        (special[SPECIAL_EXCEPTION_MASK]),
        .mode                  (mode_t'(special[SPECIAL_MODE])),
        .external_pending      (special[SPECIAL_EXTERNAL_PENDING]),
        .external_mask         (special[SPECIAL_EXTERNAL_MASK]),
        .bus_fault             (fault_bus),
        .instruction_fault     (fault_instruction),
        .arithmetic_fault      (fault_arithmetic),
        .stack_fault           (fault_stack),
        .privilege_fault       (fault_privilege),
        .tripped               (fault_tripped),
        .external_irq          (external_irq),
        .ticker_irq            (ticker_irq),
        .unmaskable_irq        (unmaskable_irq),
        .deferred_irq          (deferred_irq),
        .exception_next        (exception_next),
        .vector_index          (exception_vector_index),
        .external_selected     (external_selected),
        .external_source       (external_source_sel),
        .external_pending_set  (external_pending_set)
    );
    /* verilator lint_on UNOPTFLAT */

    always_comb begin
        s_read_control  = SCRATCH_CONTROL_NONE;
        s_write_control = SCRATCH_CONTROL_NONE;
        e_read_control  = EVALUATION_CONTROL_NONE;
        e_write_control = EVALUATION_CONTROL_NONE;
        s_clear         = '0;
        e_clear         = '0;
        for (int i = 0; i < 2; i++) begin
            s_read_index[i]  = '0;
            s_write_index[i] = '0;
            s_write_data[i]  = '0;
            e_read_index[i]  = '0;
            e_write_index[i] = '0;
            e_write_data[i]  = '0;
        end

        // Operand read for the condition (S_DECODE).
        if (state == S_DECODE && decoded_op == OP_MOVE && view.move.cond) begin
            e_read_control  = EVALUATION_CONTROL_BOTH;
            e_read_index[0] = view.move.eval;
            e_read_index[1] = view.move.mask;
        end
        if (state == S_DECODE && decoded_op == OP_LEAP && !view.leap_immediate.immediate && view.leap.cond) begin
            e_read_control  = EVALUATION_CONTROL_BOTH;
            e_read_index[0] = view.leap.eval;
            e_read_index[1] = view.leap.mask;
        end
        if (state == S_DECODE && (decoded_op == OP_GROW || decoded_op == OP_FALL) && view.frame.cond) begin
            e_read_control  = EVALUATION_CONTROL_BOTH;
            e_read_index[0] = view.frame.eval;
            e_read_index[1] = view.frame.mask;
        end
        if (state == S_DECODE && (decoded_op == OP_CALL || decoded_op == OP_TRIP) && view.frame.cond) begin
            e_read_control  = EVALUATION_CONTROL_BOTH;
            e_read_index[0] = view.frame.eval;
            e_read_index[1] = view.frame.mask;
        end

        // The ALU operands are read in S_DECODE and latched.
        if (state == S_DECODE && is_alu) begin
            s_read_control  = is_alu_binary ? SCRATCH_CONTROL_BOTH : SCRATCH_CONTROL_FIRST;
            s_read_index[0] = is_alu_binary ? view.arithmetic.src1 : (is_negate ? view.negate.src : view.extend.src);
            s_read_index[1] = view.arithmetic.src2;
        end

        // Bitwise operands are read whenever the operation is about to commit; only the
        // write is gated by the operation being valid.
        if (state == S_COMMIT && !fetch_fault && supported_op) begin
            if (is_alu) begin
                // The old destination, merged with the sized result.
                s_read_control  = SCRATCH_CONTROL_FIRST;
                s_read_index[0] = alu_dst;
            end
            if (is_bitwise1) begin
                s_read_control  = SCRATCH_CONTROL_FIRST;
                s_read_index[0] = view.bitwise1.src;
            end
            if (is_bitwise2) begin
                s_read_control  = SCRATCH_CONTROL_BOTH;
                s_read_index[0] = view.binary.src1;
                s_read_index[1] = view.binary.src2;
            end
            if (decoded_op == OP_LEAP && !leap_is_immediate) begin
                s_read_control  = SCRATCH_CONTROL_FIRST;
                s_read_index[0] = view.leap.dst;
            end
            if (decoded_op == OP_COMPARE) begin
                s_read_control  = SCRATCH_CONTROL_BOTH;
                s_read_index[0] = view.compare.a;
                s_read_index[1] = view.compare.b;
            end
            if (decoded_op == OP_FLOATING_ABS || decoded_op == OP_FLOATING_NEGATE ||
                decoded_op == OP_FLOATING_FLOOR || decoded_op == OP_FLOATING_CEIL ||
                decoded_op == OP_FLOATING_FRACTIONAL || decoded_op == OP_FLOATING_CONVERT) begin
                s_read_control  = SCRATCH_CONTROL_FIRST;
                s_read_index[0] = view.float_unary.src;
            end
            if (decoded_op == OP_FLOATING_ADDITION || decoded_op == OP_FLOATING_SUBTRACTION ||
                decoded_op == OP_FLOATING_MULTIPLICATION || decoded_op == OP_FLOATING_DIVISION) begin
                s_read_control  = SCRATCH_CONTROL_BOTH;
                s_read_index[0] = view.binary.src1;
                s_read_index[1] = view.binary.src2;
            end
        end

        // Data-memory stage owns scratch reads/writes during launch and S_MEM.
        if ((state == S_COMMIT && mem_is_op) || (state == S_MEM)) begin
            s_read_control  = mem_s_read_control;
            s_read_index    = mem_s_read_index;
            s_write_control = mem_s_write_control;
            s_write_index   = mem_s_write_index;
            s_write_data    = mem_s_write_data;
        end

        if (commit_valid) begin
            if (is_alu) begin
                s_write_control  = SCRATCH_CONTROL_FIRST;
                s_write_index[0] = alu_dst;
                s_write_data[0]  = alu_write_data;
                if (alu_cond) begin
                    e_write_control  = EVALUATION_CONTROL_FIRST;
                    e_write_index[0] = alu_eval_index;
                    e_write_data[0]  = alu_eva.raw;
                end
            end

            if (is_bitwise1 || is_bitwise2) begin
                s_write_control  = SCRATCH_CONTROL_FIRST;
                s_write_index[0] = is_bitwise2 ? view.binary.dst : view.bitwise1.dst;
                s_write_data[0]  = blu_result;
                if (is_bitwise2 ? view.binary.cond : view.bitwise1.cond) begin
                    e_write_control  = EVALUATION_CONTROL_FIRST;
                    e_write_index[0] = is_bitwise2 ? view.binary.eval : view.bitwise1.eval;
                    e_write_data[0]  = blu_evaluation;
                end
            end

            case (decoded_op)
                OP_COPY: begin
                    s_read_control   = SCRATCH_CONTROL_FIRST;
                    s_read_index[0]  = view.copy.src;
                    s_write_control  = SCRATCH_CONTROL_FIRST;
                    s_write_index[0] = view.copy.dst;
                    s_write_data[0]  = s_read_data[0];
                    if (view.copy.cond) begin
                        e_write_control  = EVALUATION_CONTROL_FIRST;
                        e_write_index[0] = view.copy.eval;
                        e_write_data[0]  = EVAL_COMPARISON_EQUAL;
                    end
                end
                OP_MOVE: begin
                    if (cond_pass && view.move.type_ == 1'b0) begin
                        // Shift the word, then clear the source. When source and
                        // destination match, port 0 (the value) wins.
                        s_read_control   = SCRATCH_CONTROL_FIRST;
                        s_read_index[0]  = view.move.src;
                        s_write_control  = SCRATCH_CONTROL_BOTH;
                        s_write_index[0] = view.move.dst;
                        s_write_data[0]  = view.move.dir
                                               ? word_t'($signed(s_read_data[0]) >>> view.move.shift)
                                               : (s_read_data[0] << view.move.shift);
                        s_write_index[1] = view.move.src;
                    end
                    if (cond_pass && view.move.type_ == 1'b1) begin
                        // The shift applies to the 8-bit value (cpu.cpp:336-347).
                        e_read_control   = EVALUATION_CONTROL_FIRST;
                        e_read_index[0]  = view.move.src;
                        e_write_control  = EVALUATION_CONTROL_BOTH;
                        e_write_index[0] = view.move.dst;
                        e_write_data[0]  = view.move.dir
                                               ? (e_read_data[0] >> view.move.shift)
                                               : (e_read_data[0] << view.move.shift);
                        e_write_index[1] = view.move.src;
                    end
                end
                OP_MOVE_IMMEDIATE: begin
                    if (view.move_immediate.eval) begin
                        e_write_control  = EVALUATION_CONTROL_FIRST;
                        e_write_index[0] = view.move_immediate.dst;
                        e_write_data[0]  = view.move_immediate.imm[7:0];
                    end else begin
                        // Partial-word write: read-modify-write on the destination.
                        s_read_control   = SCRATCH_CONTROL_FIRST;
                        s_read_index[0]  = view.move_immediate.dst;
                        s_write_control  = SCRATCH_CONTROL_FIRST;
                        s_write_index[0] = view.move_immediate.dst;
                        s_write_data[0]  = view.move_immediate.upper
                                               ? {view.move_immediate.imm, s_read_data[0][15:0]}
                                               : {s_read_data[0][31:16], view.move_immediate.imm};
                    end
                end
                OP_ZERO: begin
                    if (view.zero.type_ == REG_SCRATCH) begin
                        s_clear = view.zero.mask;
                    end else begin
                        e_clear = view.zero.mask;
                    end
                end
                OP_COMPARE: begin
                    e_write_control  = EVALUATION_CONTROL_FIRST;
                    e_write_index[0] = view.compare.e;
                    e_write_data[0]  = comp_eval.raw;
                end
                OP_FLOATING_ABS: begin
                    // Stage 1 of M11: clear the sign bit of the source float.
                    s_write_control  = SCRATCH_CONTROL_FIRST;
                    s_write_index[0] = view.float_unary.dst;
                    s_write_data[0]  = fp_abs_result;
                end
                OP_FLOATING_NEGATE: begin
                    // Stage 2 of M11: flip the sign bit of the source float.
                    s_write_control  = SCRATCH_CONTROL_FIRST;
                    s_write_index[0] = view.float_unary.dst;
                    s_write_data[0]  = fp_neg_result;
                end
                OP_FLOATING_FLOOR: begin
                    s_write_control  = SCRATCH_CONTROL_FIRST;
                    s_write_index[0] = view.float_unary.dst;
                    s_write_data[0]  = fp_floor_result;
                end
                OP_FLOATING_CEIL: begin
                    s_write_control  = SCRATCH_CONTROL_FIRST;
                    s_write_index[0] = view.float_unary.dst;
                    s_write_data[0]  = fp_ceil_result;
                end
                OP_FLOATING_FRACTIONAL: begin
                    s_write_control  = SCRATCH_CONTROL_FIRST;
                    s_write_index[0] = view.float_unary.dst;
                    s_write_data[0]  = fp_fractional_result;
                end
                OP_FLOATING_CONVERT: begin
                    s_write_control  = SCRATCH_CONTROL_FIRST;
                    s_write_index[0] = view.float_unary.dst;
                    s_write_data[0]  = fp_convert_result;
                end
                OP_FLOATING_ADDITION: begin
                    s_write_control  = SCRATCH_CONTROL_FIRST;
                    s_write_index[0] = view.binary.dst;
                    s_write_data[0]  = fp_add_result;
                    if (view.binary.cond) begin
                        e_write_control  = EVALUATION_CONTROL_FIRST;
                        e_write_index[0] = view.binary.eval;
                        e_write_data[0]  = {2'b00, fp_add_underflow, fp_add_subnormal,
                                           fp_add_rounded, fp_add_inexact, 2'b11};
                    end
                end
                OP_FLOATING_SUBTRACTION: begin
                    s_write_control  = SCRATCH_CONTROL_FIRST;
                    s_write_index[0] = view.binary.dst;
                    s_write_data[0]  = fp_sub_result;
                    if (view.binary.cond) begin
                        e_write_control  = EVALUATION_CONTROL_FIRST;
                        e_write_index[0] = view.binary.eval;
                        e_write_data[0]  = {2'b00, fp_sub_underflow, fp_sub_subnormal,
                                           fp_sub_rounded, fp_sub_inexact, 2'b11};
                    end
                end
                OP_FLOATING_MULTIPLICATION: begin
                    s_write_control  = SCRATCH_CONTROL_FIRST;
                    s_write_index[0] = view.binary.dst;
                    s_write_data[0]  = fp_mul_result;
                    if (view.binary.cond) begin
                        e_write_control  = EVALUATION_CONTROL_FIRST;
                        e_write_index[0] = view.binary.eval;
                        e_write_data[0]  = {2'b00, fp_mul_underflow, fp_mul_subnormal,
                                           fp_mul_rounded, fp_mul_inexact, 2'b11};
                    end
                end
                OP_FLOATING_DIVISION: begin
                    if (!fp_divisor_too_small) begin
                        s_write_control  = SCRATCH_CONTROL_FIRST;
                        s_write_index[0] = view.binary.dst;
                        s_write_data[0]  = fp_div_result;
                        if (view.binary.cond) begin
                            e_write_control  = EVALUATION_CONTROL_FIRST;
                            e_write_index[0] = view.binary.eval;
                            e_write_data[0]  = {2'b00, fp_div_underflow, fp_div_subnormal,
                                               fp_div_rounded, fp_div_inexact, 2'b11};
                        end
                    end
                end
                default: ;
            endcase
        end
    end

    // Next-state logic for the special registers stored in u_special.
    always_comb begin
        for (int i = 0; i < SPECIAL_COUNT; i++) begin
            special_next[i] = special[i];
        end

        // Latch external interrupt rising edges (edge detect lives in u_interrupts).
        special_next[SPECIAL_EXTERNAL_PENDING] = special[SPECIAL_EXTERNAL_PENDING] | external_pending_set;

        case (state)
            S_BOOT: begin
                for (int i = 0; i < SPECIAL_COUNT; i++) begin
                    if (boot_csr_we[i]) begin
                        special_next[i] = boot_csr_wdata;
                    end
                end
            end

            S_COMMIT: begin
                if (mem_is_op) begin
                    // Data-memory transaction starts; special registers commit when u_mem finishes.
                end else if (commit_valid && decoded_op == OP_BACK && view.back.zero) begin
                    special_next[SPECIAL_PROGRAM_ADDRESS] = special[SPECIAL_RETURN_ADDRESS];
                end else if (commit_valid && decoded_op == OP_CALL && cond_pass) begin
                    special_next[SPECIAL_RETURN_ADDRESS] = special[SPECIAL_PROGRAM_ADDRESS] + address_t'(WORD_BYTES);
                end else begin
                    if (!fetch_fault && decoded_valid && supported_op) begin
                        if (decoded_op == OP_LEAP) begin
                            if (leap_is_immediate) begin
                                if (view.leap_immediate.save)
                                    special_next[SPECIAL_RETURN_ADDRESS] = special[SPECIAL_PROGRAM_ADDRESS] + address_t'(WORD_BYTES);
                                special_next[SPECIAL_PROGRAM_ADDRESS] = leap_imm_target;
                            end else if (cond_pass) begin
                                if (view.leap.save)
                                    special_next[SPECIAL_RETURN_ADDRESS] = special[SPECIAL_PROGRAM_ADDRESS] + address_t'(WORD_BYTES);
                                if (!leap_overflow)
                                    special_next[SPECIAL_PROGRAM_ADDRESS] = leap_target;
                            end
                        end
                        if (decoded_op == OP_BACK && !view.back.zero) begin
                            special_next[SPECIAL_PROGRAM_ADDRESS] = special[SPECIAL_RETURN_ADDRESS];
                        end
                        if (decoded_op == OP_GROW || decoded_op == OP_FALL) begin
                            if (cond_pass && !stack_fault_this) begin
                                if (decoded_op == OP_GROW)
                                    special_next[SPECIAL_STACK_CURRENT] = special[SPECIAL_STACK_CURRENT] - (address_t'(view.frame.imm) << WORD_BYTES_SHIFT);
                                else
                                    special_next[SPECIAL_STACK_CURRENT] = special[SPECIAL_STACK_CURRENT] + (address_t'(view.frame.imm) << WORD_BYTES_SHIFT);
                            end
                        end
                        if (decoded_op == OP_TRIP && cond_pass && !mode_t'(special[SPECIAL_MODE]).nonprivileged) begin
                            special_next[SPECIAL_NUMERAL] = (special[SPECIAL_NUMERAL] & 32'h0000FFFF) |
                                                            (32'(view.trip.imm) << 16);
                        end
                    end

                    special_next[SPECIAL_PERFORMANCE_COUNTER] = special[SPECIAL_PERFORMANCE_COUNTER] + 32'd1;
                    special_next[SPECIAL_EXCEPTION]           = exception_next;
                    special_next[SPECIAL_MODE]                = (exception_next != '0) ? MODE_EXCEPTION : special[SPECIAL_MODE];

                    if (exception_next != '0) begin
                        if (external_selected) begin
                            special_next[SPECIAL_EXTERNAL_SOURCE]  = 32'(external_source_sel);
                            special_next[SPECIAL_EXTERNAL_PENDING] =
                                special[SPECIAL_EXTERNAL_PENDING] & ~(32'd1 << external_source_sel);
                        end
                    end else if (!control_transferred) begin
                        special_next[SPECIAL_PROGRAM_ADDRESS] = special[SPECIAL_PROGRAM_ADDRESS] + address_t'(WORD_BYTES);
                    end
                end
            end

            S_MEM: begin
                if (mem_done) begin
                    if (mem_stack_current_we) begin
                        special_next[SPECIAL_STACK_CURRENT] = mem_stack_current_wdata;
                    end
                    special_next[SPECIAL_PERFORMANCE_COUNTER] = special[SPECIAL_PERFORMANCE_COUNTER] + 32'd1;
                    special_next[SPECIAL_EXCEPTION]           = exception_next;
                    special_next[SPECIAL_MODE]                = (exception_next != '0) ? MODE_EXCEPTION : special[SPECIAL_MODE];
                    if (exception_next == '0) begin
                        special_next[SPECIAL_PROGRAM_ADDRESS] = special[SPECIAL_PROGRAM_ADDRESS] + address_t'(WORD_BYTES);
                    end
                end
            end

            S_BACK_RESPONSE: begin
                if (mem_rsp_valid && mem_rsp_ready) begin
                    special_next[SPECIAL_PERFORMANCE_COUNTER] = special[SPECIAL_PERFORMANCE_COUNTER] + 32'd1;
                    special_next[SPECIAL_EXCEPTION]           = exception_next;
                    special_next[SPECIAL_MODE]                = (exception_next != '0) ? MODE_EXCEPTION : special[SPECIAL_MODE];
                    if (exception_next == '0) begin
                        special_next[SPECIAL_RETURN_ADDRESS] = mem_rsp_data;
                    end
                end
            end

            S_CALL_RESPONSE: begin
                if (mem_rsp_valid && mem_rsp_ready) begin
                    special_next[SPECIAL_PERFORMANCE_COUNTER] = special[SPECIAL_PERFORMANCE_COUNTER] + 32'd1;
                    special_next[SPECIAL_EXCEPTION]           = exception_next;
                    special_next[SPECIAL_MODE]                = (exception_next != '0) ? MODE_EXCEPTION : special[SPECIAL_MODE];
                    if (exception_next == '0) begin
                        special_next[SPECIAL_NUMERAL]         = (special[SPECIAL_NUMERAL] & 32'hFFFF0000) |
                                                                32'(view.frame.imm);
                        special_next[SPECIAL_PROGRAM_ADDRESS] = mem_rsp_data;
                    end
                end
            end

            S_VECTOR_RESPONSE: begin
                if (mem_rsp_valid && mem_rsp_ready && !mem_rsp_fault && (external_fetch_state != 2'd1)) begin
                    special_next[SPECIAL_PROGRAM_ADDRESS] = mem_rsp_data;
                end
            end

            default: ;
        endcase
    end

    always_ff @(posedge clk) begin
        retire      <= 1'b0;
        unsupported <= 1'b0;

        if (reset) begin
            state       <= S_BOOT;
            halted      <= 1'b0;
            instruction <= ERASED_WORD;
            fetch_fault <= 1'b0;
            vector_index <= '0;
            external_table_base <= '0;
            external_fetch_state <= 2'd0;
            dbg <= '0;

            cond_pass   <= 1'b0;
            op_a        <= '0;
            op_b        <= '0;
        end else begin
            case (state)
                S_BOOT: begin
                    if (boot_done) begin
                        state <= S_FETCH_REQUEST;
                    end
                end

                S_FETCH_REQUEST: begin
                    if (mem_req_ready) begin
                        state <= S_FETCH_RESPONSE;
                    end
                end

                S_FETCH_RESPONSE: begin
                    if (mem_rsp_valid && mem_rsp_ready) begin
                        instruction <= mem_rsp_data;
                        fetch_fault <= mem_rsp_fault;
                        state       <= S_DECODE;
                    end
                end

                S_DECODE: begin
                    // The operand read stage: the evaluation file is read for the
                    // condition and the verdict is held for S_COMMIT.
                    if (decoded_op == OP_LEAP && !view.leap_immediate.immediate) begin
                        if (view.leap.cond)
                            cond_pass <= ((e_read_data[0] & e_read_data[1]) != 8'd0);
                        else
                            cond_pass <= 1'b1;
                    end else if (decoded_op == OP_MOVE) begin
                        if (view.move.cond)
                            cond_pass <= ((e_read_data[0] & e_read_data[1]) != 8'd0);
                        else
                            cond_pass <= 1'b1;
                    end else if (decoded_op == OP_GROW || decoded_op == OP_FALL) begin
                        if (view.frame.cond)
                            cond_pass <= ((e_read_data[0] & e_read_data[1]) != 8'd0);
                        else
                            cond_pass <= 1'b1;
                    end else if (decoded_op == OP_CALL || decoded_op == OP_TRIP) begin
                        if (view.frame.cond)
                            cond_pass <= ((e_read_data[0] & e_read_data[1]) != 8'd0);
                        else
                            cond_pass <= 1'b1;
                    end else begin
                        cond_pass <= 1'b1;
                    end
                    op_a      <= s_read_data[0];
                    op_b      <= s_read_data[1];
                    state     <= S_COMMIT;
                end

                S_COMMIT: begin
                    if (mem_is_op) begin
                        if (mem_accepted) begin
                            state <= S_MEM;
                        end
                    end else if (commit_valid && decoded_op == OP_BACK && view.back.zero) begin
                        if (mem_req_ready) begin
                            state <= S_BACK_RESPONSE;
                        end else begin
                            state <= S_COMMIT;
                        end
                    end else if (commit_valid && decoded_op == OP_CALL && cond_pass) begin
                        if (mem_req_ready) begin
                            state <= S_CALL_RESPONSE;
                        end else begin
                            state <= S_COMMIT;
                        end
                    end else begin
                        state <= S_FETCH_REQUEST;

                        if (fetch_fault) begin
                            // No instruction: Cycle() substitutes a noop and advances.
                        end else if (!decoded_valid) begin
                            // Undefined opcode: an instruction fault, handled below.
                        end else if (supported_op) begin
                            // Register and CSR writes are driven combinationally into their submodules.
                            if (decoded_op == OP_HALT && !mode_t'(special[SPECIAL_MODE]).nonprivileged) begin
                                halted <= 1'b1;
                                state  <= S_HALTED;
                            end
                        end else begin
                            unsupported <= 1'b1;
                        end

                        if (exception_next != '0) begin
                            // Any pending exception sends the next fetch through the vector table.
                            dbg <= '{external_pending: special[SPECIAL_EXTERNAL_PENDING],
                                     last_exception_type: 5'(exception_vector_index)};
                            if (external_selected) begin
                                external_fetch_state <= 2'd1;
                            end else begin
                                external_fetch_state <= 2'd0;
                            end
                            vector_index <= exception_vector_index;
                            state        <= S_VECTOR_REQUEST;
                        end else begin
                            retire <= 1'b1;
                        end
                    end
                end

                S_MEM: begin
                    if (mem_done) begin
                        if (exception_next != '0) begin
                            vector_index <= exception_vector_index;
                            state        <= S_VECTOR_REQUEST;
                        end else begin
                            retire <= 1'b1;
                            state  <= S_FETCH_REQUEST;
                        end
                    end
                end

                S_BACK_RESPONSE: begin
                    if (mem_rsp_valid && mem_rsp_ready) begin
                        if (exception_next != '0) begin
                            vector_index <= exception_vector_index;
                            state        <= S_VECTOR_REQUEST;
                        end else begin
                            retire <= 1'b1;
                            state  <= S_FETCH_REQUEST;
                        end
                    end
                end

                S_CALL_RESPONSE: begin
                    if (mem_rsp_valid && mem_rsp_ready) begin
                        if (exception_next != '0) begin
                            vector_index <= exception_vector_index;
                            state        <= S_VECTOR_REQUEST;
                        end else begin
                            retire <= 1'b1;
                            state  <= S_FETCH_REQUEST;
                        end
                    end
                end

                S_VECTOR_REQUEST: begin
                    if (mem_req_ready) begin
                        state <= S_VECTOR_RESPONSE;
                    end
                end

                S_VECTOR_RESPONSE: begin
                    if (mem_rsp_valid && mem_rsp_ready) begin
                        // GetHandler(): the handler, or the reset handler when that read faults.
                        if (!mem_rsp_fault) begin
                            if (external_fetch_state == 2'd1) begin
                                external_table_base  <= mem_rsp_data;
                                external_fetch_state <= 2'd2;
                                state                <= S_VECTOR_REQUEST;
                            end else if (external_fetch_state == 2'd2) begin
                                retire               <= 1'b1;
                                external_fetch_state <= 2'd0;
                                state                <= halted ? S_HALTED : S_FETCH_REQUEST;
                            end else begin
                                retire <= 1'b1;
                                state  <= halted ? S_HALTED : S_FETCH_REQUEST;
                            end
                        end else if (vector_index != 4'(BOOT_RESET_HANDLER)) begin
                            vector_index <= 4'(BOOT_RESET_HANDLER);
                            state        <= S_VECTOR_REQUEST;
                        end else begin
                            // Cycle() throws here: there is no handler to run.
                            halted <= 1'b1;
                            state  <= S_HALTED;
                        end
                    end
                end

                S_HALTED: begin
                    // Cycle() returns immediately once halted; hold until reset.
                end

                default: state <= S_FETCH_REQUEST;
            endcase
        end
    end

endmodule
