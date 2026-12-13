// Data-memory stage: owns LOAD, SAVE, SWAP, PUSH and PULL.
//
// In S_COMMIT, `start` is asserted when an instruction is valid to commit.
// If `decoded_op` is a data-memory instruction that requires bus traffic,
// `is_op` is high and `mem_stage` drives the request (for LOAD/SAVE/SWAP) or
// latches the multi-word stack transfer (for PUSH/PULL). Once `accepted` is
// high on a rising clock edge, the processor enters `S_MEM` and delegates bus
// and scratch-file control to `mem_stage` until `done` pulses on the final
// response handshake.
//
// Encoding validation (`encoding_valid`) and stack bounds checks (`stack_fault`)
// are evaluated combinationally so faults suppress bus traffic before any
// transaction is issued.
import isa::*;

module mem_stage (
    input  logic             clk,
    input  logic             reset,

    // Handshake with processor.sv (start = state == S_COMMIT && commit_valid).
    input  logic             start,
    input  op_e              decoded_op,
    input  instruction_t     view,
    output logic             is_op,
    output logic             accepted,
    output logic             done,

    // Pre-launch and response-time fault signals.
    output logic             encoding_valid,
    output logic             stack_fault,
    output logic             bus_fault,

    // Special-register inputs and stack-pointer commit strobe (for PUSH/PULL).
    input  address_t         program_address,
    input  address_t         stack_base,
    input  address_t         stack_current,
    input  address_t         stack_limit,
    output logic             stack_current_we,
    output address_t         stack_current_wdata,

    // Scratch register-file port requests owned while active (S_COMMIT launch or S_MEM).
    output scratch_control_t s_read_control,
    output scratch_index_t   s_read_index[0:1],
    input  word_t            s_read_data[0:1],
    output scratch_control_t s_write_control,
    output scratch_index_t   s_write_index[0:1],
    output word_t            s_write_data[0:1],

    // Unified word-bus master slice.
    output logic             mem_req_valid,
    input  logic             mem_req_ready,
    output logic             mem_write,
    output address_t         mem_addr,
    output word_t                  mem_wdata,
    output logic [WORD_BYTES-1:0]  mem_wstrb,
    input  logic             mem_rsp_valid,
    output logic             mem_rsp_ready,
    input  word_t            mem_rsp_data,
    input  logic             mem_rsp_fault
);
    typedef enum logic [2:0] {
        M_IDLE,
        M_LOAD_RESPONSE,
        M_SAVE_RESPONSE,
        M_SWAP_READ_RESPONSE,
        M_SWAP_WRITE_REQUEST,
        M_SWAP_WRITE_RESPONSE,
        M_PUSH_PULL_REQUEST,
        M_PUSH_PULL_RESPONSE
    } mem_state_e;

    mem_state_e  mstate;

    // Latched swap operands and read data, held across the two bus transactions.
    address_t    swap_address_reg;
    word_t       swap_wdata_reg;
    word_t       swap_read_data_reg;

    // Multi-word PUSH/PULL transfer state.
    logic                         push_pull_is_push;
    logic [SCRATCH_COUNT-1:0]     push_pull_mask;
    logic [SCRATCH_INDEX_W:0]     push_pull_index;
    address_t                     push_pull_address;
    address_t                     push_pull_end;
    logic                         push_pull_bus_fault;

    function automatic int first_set_bit(input logic [SCRATCH_COUNT-1:0] mask);
        for (int i = 0; i < SCRATCH_COUNT; i++)
            if (mask[i]) return i;
        return SCRATCH_COUNT;
    endfunction

    function automatic int next_set_bit(input logic [SCRATCH_COUNT-1:0] mask, input int after);
        for (int i = after + 1; i < SCRATCH_COUNT; i++)
            if (mask[i]) return i;
        return SCRATCH_COUNT;
    endfunction

    // Validate LOAD/SAVE size/shift and special-base selector (0=PA, 4=SCA).
    always_comb begin
        encoding_valid = 1'b1;
        if (decoded_op == OP_LOAD || decoded_op == OP_SAVE) begin
            case (view.memory.size)
                SIZE_BYTE: encoding_valid = 1'b1;
                SIZE_HALF: encoding_valid = view.memory.shift <= 1;
                SIZE_WORD: encoding_valid = view.memory.shift == 0;
                default:   encoding_valid = 1'b0;
            endcase
            if (view.memory.special && view.memory.base != 4 && view.memory.base != 0) begin
                encoding_valid = 1'b0;
            end
        end
    end

    // PUSH/PULL bounds check in double-word precision (matches Stack::ContainsBlock).
    localparam int PUSH_PULL_COUNT_W = SCRATCH_INDEX_W + 1;
    logic [PUSH_PULL_COUNT_W-1:0] push_pull_count;
    word_t                        push_pull_size;
    logic                         push_pull_bounds_ok;
    long_t                        push_pull_end64;

    always_comb begin
        push_pull_count = PUSH_PULL_COUNT_W'($countones(view.push_pull.mask));
        push_pull_size  = word_t'(push_pull_count) * word_t'(WORD_BYTES);
        if (decoded_op == OP_PUSH) begin
            push_pull_end64     = long_t'(stack_current) - long_t'(push_pull_size);
            push_pull_bounds_ok = (long_t'(stack_base) <= push_pull_end64) &&
                                  (push_pull_end64 <= long_t'(stack_limit)) &&
                                  (long_t'(push_pull_size) <= long_t'(stack_limit) - push_pull_end64);
        end else begin
            push_pull_end64     = long_t'(stack_current) + long_t'(push_pull_size);
            push_pull_bounds_ok = (long_t'(stack_base) <= long_t'(stack_current)) &&
                                  (long_t'(stack_current) <= long_t'(stack_limit)) &&
                                  (long_t'(push_pull_size) <= long_t'(stack_limit) - long_t'(stack_current));
        end
    end

    assign stack_fault = (mstate == M_IDLE) &&
                         (decoded_op == OP_PUSH || decoded_op == OP_PULL) &&
                         !push_pull_bounds_ok;

    // Effective addresses for LOAD/SAVE and SWAP.
    address_t load_address;
    always_comb begin
        if (view.memory.special) begin
            load_address = (view.memory.base == 4) ? stack_current : program_address;
        end else begin
            load_address = s_read_data[0] + (view.memory.off ? address_t'(view.memory.imm) : '0);
        end
    end

    address_t swap_address;
    assign swap_address = s_read_data[0];

    // Extract byte/half/word lane for LOAD responses.
    word_t load_value;
    always_comb begin
        case (view.memory.size)
            SIZE_BYTE: load_value = (mem_rsp_data >> (view.memory.shift * 8)) & 32'h0000_00FF;
            SIZE_HALF: load_value = (mem_rsp_data >> (view.memory.shift * 16)) & 32'h0000_FFFF;
            default:   load_value = mem_rsp_data;
        endcase
    end

    // Launch classification when idle.
    logic is_single_req_op;
    logic is_push_pull_transfer;
    assign is_single_req_op      = (decoded_op == OP_LOAD) || (decoded_op == OP_SAVE) || (decoded_op == OP_SWAP);
    assign is_push_pull_transfer = (decoded_op == OP_PUSH || decoded_op == OP_PULL) &&
                                   push_pull_bounds_ok && (push_pull_count != '0);

    assign is_op    = (mstate == M_IDLE) && start && (is_single_req_op || is_push_pull_transfer);
    assign accepted = (mstate == M_IDLE) && start &&
                      ((is_single_req_op && mem_req_ready) || is_push_pull_transfer);

    logic push_pull_last_beat;
    assign push_pull_last_beat = (next_set_bit(push_pull_mask, int'(push_pull_index)) >= SCRATCH_COUNT);

    // Completion, bus fault, and stack-pointer writeback strobes.
    always_comb begin
        done                = 1'b0;
        bus_fault           = 1'b0;
        stack_current_we    = 1'b0;
        stack_current_wdata = push_pull_end;

        if (!reset && mem_rsp_valid && mem_rsp_ready) begin
            case (mstate)
                M_LOAD_RESPONSE,
                M_SAVE_RESPONSE,
                M_SWAP_WRITE_RESPONSE: begin
                    done      = 1'b1;
                    bus_fault = mem_rsp_fault;
                end
                M_SWAP_READ_RESPONSE: begin
                    if (mem_rsp_fault) begin
                        done      = 1'b1;
                        bus_fault = 1'b1;
                    end
                end
                M_PUSH_PULL_RESPONSE: begin
                    if (push_pull_last_beat) begin
                        done             = 1'b1;
                        bus_fault        = push_pull_bus_fault || mem_rsp_fault;
                        stack_current_we = 1'b1;
                    end
                end
                default: ;
            endcase
        end
    end

    // Bus master signals.
    always_comb begin
        mem_req_valid = !reset && (
                            ((mstate == M_IDLE) && start && is_single_req_op) ||
                            (mstate == M_SWAP_WRITE_REQUEST) ||
                            (mstate == M_PUSH_PULL_REQUEST)
                        );
        mem_rsp_ready = !reset && (
                            (mstate == M_LOAD_RESPONSE) ||
                            (mstate == M_SAVE_RESPONSE) ||
                            (mstate == M_SWAP_READ_RESPONSE) ||
                            (mstate == M_SWAP_WRITE_RESPONSE) ||
                            (mstate == M_PUSH_PULL_RESPONSE)
                        );
        mem_write = 1'b0;
        mem_addr  = '0;
        mem_wdata = '0;
        mem_wstrb = '0;

        if ((mstate == M_IDLE) && start && is_single_req_op) begin
            mem_addr = (decoded_op == OP_SWAP) ? swap_address : load_address;
            if (decoded_op == OP_SAVE) begin
                mem_write = 1'b1;
                case (view.memory.size)
                    SIZE_BYTE: begin
                        mem_wstrb = 4'b0001 << view.memory.shift;
                        mem_wdata = word_t'(s_read_data[1][7:0]) << (view.memory.shift * 8);
                    end
                    SIZE_HALF: begin
                        mem_wstrb = 4'b0011 << (view.memory.shift * 2);
                        mem_wdata = word_t'(s_read_data[1][15:0]) << (view.memory.shift * 16);
                    end
                    default: begin
                        mem_wstrb = 4'b1111;
                        mem_wdata = s_read_data[1];
                    end
                endcase
            end
        end else if (mstate == M_SWAP_WRITE_REQUEST) begin
            mem_write = 1'b1;
            mem_addr  = swap_address_reg;
            mem_wdata = swap_wdata_reg;
            mem_wstrb = 4'b1111;
        end else if (mstate == M_PUSH_PULL_REQUEST) begin
            mem_addr = push_pull_address;
            if (push_pull_is_push) begin
                mem_write = 1'b1;
                mem_wdata = s_read_data[0];
                mem_wstrb = 4'b1111;
            end
        end
    end

    // Scratch register-file reads and writes owned by this stage.
    always_comb begin
        s_read_control  = SCRATCH_CONTROL_NONE;
        s_write_control = SCRATCH_CONTROL_NONE;
        for (int i = 0; i < 2; i++) begin
            s_read_index[i]  = '0;
            s_write_index[i] = '0;
            s_write_data[i]  = '0;
        end

        case (mstate)
            M_IDLE: begin
                if (start) begin
                    if (decoded_op == OP_LOAD) begin
                        s_read_control  = SCRATCH_CONTROL_FIRST;
                        s_read_index[0] = view.memory.base;
                    end else if (decoded_op == OP_SAVE) begin
                        s_read_control  = SCRATCH_CONTROL_BOTH;
                        s_read_index[0] = view.memory.base;
                        s_read_index[1] = view.memory.reg_;
                    end else if (decoded_op == OP_SWAP) begin
                        s_read_control  = SCRATCH_CONTROL_BOTH;
                        s_read_index[0] = view.swap.b;
                        s_read_index[1] = view.swap.a;
                    end
                end
            end

            M_LOAD_RESPONSE: begin
                if (mem_rsp_valid && mem_rsp_ready && !mem_rsp_fault) begin
                    s_read_control  = SCRATCH_CONTROL_FIRST;
                    s_read_index[0] = view.memory.base;
                    if (view.memory.off == 1'b0) begin
                        s_write_control  = SCRATCH_CONTROL_BOTH;
                        s_write_index[0] = view.memory.base;
                        s_write_data[0]  = s_read_data[0] + address_t'(view.memory.imm);
                        s_write_index[1] = view.memory.reg_;
                        s_write_data[1]  = load_value;
                    end else begin
                        s_write_control  = SCRATCH_CONTROL_FIRST;
                        s_write_index[0] = view.memory.reg_;
                        s_write_data[0]  = load_value;
                    end
                end
            end

            M_SAVE_RESPONSE: begin
                if (mem_rsp_valid && mem_rsp_ready && !mem_rsp_fault && (view.memory.off == 1'b0)) begin
                    s_read_control   = SCRATCH_CONTROL_FIRST;
                    s_read_index[0]  = view.memory.base;
                    s_write_control  = SCRATCH_CONTROL_FIRST;
                    s_write_index[0] = view.memory.base;
                    s_write_data[0]  = s_read_data[0] + address_t'(view.memory.imm);
                end
            end

            M_SWAP_WRITE_RESPONSE: begin
                if (mem_rsp_valid && mem_rsp_ready && !mem_rsp_fault) begin
                    s_write_control  = SCRATCH_CONTROL_FIRST;
                    s_write_index[0] = view.swap.a;
                    s_write_data[0]  = swap_read_data_reg;
                end
            end

            M_PUSH_PULL_REQUEST: begin
                if (push_pull_is_push) begin
                    s_read_control  = SCRATCH_CONTROL_FIRST;
                    s_read_index[0] = scratch_index_t'(push_pull_index);
                end
            end

            M_PUSH_PULL_RESPONSE: begin
                if (mem_rsp_valid && mem_rsp_ready && !mem_rsp_fault && !push_pull_is_push) begin
                    s_write_control  = SCRATCH_CONTROL_FIRST;
                    s_write_index[0] = scratch_index_t'(push_pull_index);
                    s_write_data[0]  = mem_rsp_data;
                end
            end

            default: ;
        endcase
    end

    always_ff @(posedge clk) begin
        if (reset) begin
            mstate              <= M_IDLE;
            swap_address_reg    <= '0;
            swap_wdata_reg      <= '0;
            swap_read_data_reg  <= '0;
            push_pull_is_push   <= 1'b0;
            push_pull_mask      <= '0;
            push_pull_index     <= '0;
            push_pull_address   <= '0;
            push_pull_end       <= '0;
            push_pull_bus_fault <= 1'b0;
        end else begin
            case (mstate)
                M_IDLE: begin
                    if (start) begin
                        if (is_single_req_op && mem_req_ready) begin
                            if (decoded_op == OP_SWAP) begin
                                swap_address_reg <= swap_address;
                                swap_wdata_reg   <= s_read_data[1];
                                mstate           <= M_SWAP_READ_RESPONSE;
                            end else begin
                                mstate <= (decoded_op == OP_LOAD) ? M_LOAD_RESPONSE : M_SAVE_RESPONSE;
                            end
                        end else if (is_push_pull_transfer) begin
                            push_pull_is_push   <= (decoded_op == OP_PUSH);
                            push_pull_mask      <= view.push_pull.mask;
                            push_pull_index     <= PUSH_PULL_COUNT_W'(first_set_bit(view.push_pull.mask));
                            push_pull_address   <= (decoded_op == OP_PUSH) ? address_t'(push_pull_end64) : stack_current;
                            push_pull_end       <= address_t'(push_pull_end64);
                            push_pull_bus_fault <= 1'b0;
                            mstate              <= M_PUSH_PULL_REQUEST;
                        end
                    end
                end

                M_LOAD_RESPONSE,
                M_SAVE_RESPONSE,
                M_SWAP_WRITE_RESPONSE: begin
                    if (mem_rsp_valid && mem_rsp_ready) begin
                        mstate <= M_IDLE;
                    end
                end

                M_SWAP_READ_RESPONSE: begin
                    if (mem_rsp_valid && mem_rsp_ready) begin
                        if (mem_rsp_fault) begin
                            mstate <= M_IDLE;
                        end else begin
                            swap_read_data_reg <= mem_rsp_data;
                            mstate             <= M_SWAP_WRITE_REQUEST;
                        end
                    end
                end

                M_SWAP_WRITE_REQUEST: begin
                    if (mem_req_ready) begin
                        mstate <= M_SWAP_WRITE_RESPONSE;
                    end
                end

                M_PUSH_PULL_REQUEST: begin
                    if (mem_req_ready) begin
                        mstate <= M_PUSH_PULL_RESPONSE;
                    end
                end

                M_PUSH_PULL_RESPONSE: begin
                    if (mem_rsp_valid && mem_rsp_ready) begin
                        if (mem_rsp_fault) begin
                            push_pull_bus_fault <= 1'b1;
                        end
                        push_pull_address <= push_pull_address + address_t'(WORD_BYTES);
                        push_pull_index   <= PUSH_PULL_COUNT_W'(next_set_bit(push_pull_mask, int'(push_pull_index)));
                        if (push_pull_last_beat) begin
                            mstate <= M_IDLE;
                        end else begin
                            mstate <= M_PUSH_PULL_REQUEST;
                        end
                    end
                end

                default: mstate <= M_IDLE;
            endcase
        end
    end
endmodule
