# Processor FSM

Mermaid view of the serialized processor FSM in `rtl/processor.sv`. Update this diagram whenever the FSM changes.

```mermaid
stateDiagram-v2
    [*] --> S_BOOT : reset
    S_BOOT --> S_FETCH_REQUEST : boot_done (u_boot finished 5 vector-table reads)

    S_FETCH_REQUEST --> S_FETCH_RESPONSE : mem_req_ready
    S_FETCH_RESPONSE --> S_DECODE : mem_rsp_valid && mem_rsp_ready
    S_DECODE --> S_COMMIT : (always)

    S_COMMIT --> S_MEM : mem_is_op && mem_accepted (LOAD, SAVE, SWAP, PUSH, PULL)
    S_COMMIT --> S_BACK_RESPONSE : commit_valid && OP_BACK && zero && mem_req_ready
    S_COMMIT --> S_CALL_RESPONSE : commit_valid && OP_CALL && cond_pass && mem_req_ready
    S_COMMIT --> S_FETCH_REQUEST : otherwise (retire, or redirect on exception)

    S_MEM --> S_FETCH_REQUEST : mem_done && no exception (retire)
    S_MEM --> S_VECTOR_REQUEST : mem_done && exception pending

    S_BACK_RESPONSE --> S_FETCH_REQUEST : mem_rsp_valid && mem_rsp_ready (retire or redirect)

    S_CALL_RESPONSE --> S_FETCH_REQUEST : mem_rsp_valid && mem_rsp_ready (retire or redirect)

    S_COMMIT --> S_VECTOR_REQUEST : exception pending
    S_BACK_RESPONSE --> S_VECTOR_REQUEST : exception pending
    S_CALL_RESPONSE --> S_VECTOR_REQUEST : exception pending

    S_VECTOR_REQUEST --> S_VECTOR_RESPONSE : mem_req_ready
    S_VECTOR_RESPONSE --> S_FETCH_REQUEST : handler read OK
    S_VECTOR_RESPONSE --> S_VECTOR_REQUEST : handler read faults (retry with reset handler)
    S_VECTOR_RESPONSE --> S_HALTED : reset handler read faults

    S_COMMIT --> S_HALTED : OP_HALT
    S_HALTED --> S_HALTED : (hold until reset)
```

Notes:

- Reset boots from the vector table through `S_BOOT` (`u_boot` in `rtl/boot.sv`).
- `S_COMMIT` launches data-memory operations into `S_MEM` (`u_mem` in `rtl/mem_stage.sv`, which owns `load`, `save`, `swap`, `push`, and `pull`); other instructions retire on the same edge.
- Inside `u_mem`, `swap` performs read then write and commits `Sa` only on a successful write response; `push`/`pull` step ascending across the selected register mask.
- `S_VECTOR_*` services exception handler fetches.
- `halted` holds in `S_HALTED` until reset.