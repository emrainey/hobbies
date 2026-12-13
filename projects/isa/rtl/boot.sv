// Reset vector-table boot controller.
//
// After reset, reads the five boot words from DEFAULT_VECTOR_TABLE_ADDRESS
// (matching Processor::Reset()):
//   0: stack_initial            -> SPECIAL_STACK_LIMIT, SPECIAL_STACK_CURRENT
//   1: stack_boundary           -> SPECIAL_STACK_BASE
//   2: exception_stack_initial  -> SPECIAL_EXCEPTION_STACK_LIMIT, SPECIAL_EXCEPTION_STACK_CURRENT
//   3: exception_stack_boundary -> SPECIAL_EXCEPTION_STACK_BASE
//   4: reset_handler            -> SPECIAL_PROGRAM_ADDRESS, SPECIAL_RETURN_ADDRESS
//
// A faulting read leaves the corresponding CSR(s) at their reset defaults.
// `done` pulses combinationally on the final response handshake so the
// processor FSM can enter fetch on the very next cycle, matching `booted`.
import isa::*;

module boot (
    input  logic                     clk,
    input  logic                     reset,

    // Read-only word bus slice owned while booting.
    output logic                     mem_req_valid,
    input  logic                     mem_req_ready,
    output address_t                 mem_addr,
    input  logic                     mem_rsp_valid,
    output logic                     mem_rsp_ready,
    input  word_t                    mem_rsp_data,
    input  logic                     mem_rsp_fault,

    // Combinational CSR write strobes emitted on each non-faulting boot response.
    output logic [SPECIAL_COUNT-1:0] csr_we,
    output word_t                    csr_wdata,

    // Combinational pulse on the final boot response handshake; registered
    // level once the boot sequence has completed.
    output logic                     done,
    output logic                     booted
);
    typedef enum logic [1:0] {
        B_REQUEST,
        B_RESPONSE,
        B_DONE
    } boot_state_e;

    boot_state_e bstate;
    logic [2:0]  boot_index;

    assign booted        = (bstate == B_DONE);
    assign mem_req_valid = !reset && (bstate == B_REQUEST);
    assign mem_rsp_ready = !reset && (bstate == B_RESPONSE);
    assign mem_addr      = (bstate == B_REQUEST)
                             ? (DEFAULT_VECTOR_TABLE_ADDRESS + (address_t'(boot_index) << WORD_BYTES_SHIFT))
                             : '0;
    assign done          = !reset && (bstate == B_RESPONSE) && mem_rsp_valid &&
                           (boot_index == BOOT_RESET_HANDLER);

    always_comb begin
        csr_we    = '0;
        csr_wdata = mem_rsp_data;
        if (!reset && (bstate == B_RESPONSE) && mem_rsp_valid && !mem_rsp_fault) begin
            case (boot_index)
                BOOT_STACK_INITIAL: begin
                    csr_we[SPECIAL_STACK_LIMIT]   = 1'b1;
                    csr_we[SPECIAL_STACK_CURRENT] = 1'b1;
                end
                BOOT_STACK_BOUNDARY: begin
                    csr_we[SPECIAL_STACK_BASE] = 1'b1;
                end
                BOOT_EXC_STACK_INITIAL: begin
                    csr_we[SPECIAL_EXCEPTION_STACK_LIMIT]   = 1'b1;
                    csr_we[SPECIAL_EXCEPTION_STACK_CURRENT] = 1'b1;
                end
                BOOT_EXC_STACK_BOUNDARY: begin
                    csr_we[SPECIAL_EXCEPTION_STACK_BASE] = 1'b1;
                end
                default: begin
                    csr_we[SPECIAL_PROGRAM_ADDRESS] = 1'b1;
                    csr_we[SPECIAL_RETURN_ADDRESS]  = 1'b1;
                end
            endcase
        end
    end

    always_ff @(posedge clk) begin
        if (reset) begin
            bstate     <= B_REQUEST;
            boot_index <= '0;
        end else begin
            case (bstate)
                B_REQUEST: begin
                    if (mem_req_ready) begin
                        bstate <= B_RESPONSE;
                    end
                end

                B_RESPONSE: begin
                    if (mem_rsp_valid && mem_rsp_ready) begin
                        if (boot_index == BOOT_RESET_HANDLER) begin
                            boot_index <= '0;
                            bstate     <= B_DONE;
                        end else begin
                            boot_index <= boot_index + 1'b1;
                            bstate     <= B_REQUEST;
                        end
                    end
                end

                B_DONE: begin
                    // Hold until reset.
                end

                default: begin
                    bstate     <= B_REQUEST;
                    boot_index <= '0;
                end
            endcase
        end
    end
endmodule
