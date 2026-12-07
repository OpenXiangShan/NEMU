# XSAI EVU reference

The XSAI EVU executes custom0 vector commands with its own configuration,
exception flags and 32 vector registers. The default EVU reference models
4096-bit registers and a 512-bit datapath. Core RVV and AME retain their
own register files. Only an explicit EVU store publishes its data to memory.

## Build and run

From the repository root, build the reference for
`DefaultExternalVectorMatrixConfig` and run its host regression.

```sh
export NEMU_HOME="$PWD"
make riscv64-xs-evu-ref_defconfig
make -j8
make -C tools/evu-ref-test
ref="$NEMU_HOME/build/riscv64-nemu-interpreter-so"
tools/evu-ref-test/evu_compute_ref_test "$ref"
```

The test executes encoded instructions through NEMU and checks registers,
memory writes, flags, permissions, trap state and the absence of pending
commands after completion. To compare a guest against the RTL, pass this
shared object to the matching XSAI emulator with `--diff "$ref"`.
For standalone EVU memory tests, disable `PERF_OPT` and enable
`RV_PMA_CHECK` and `RV_PMP_CHECK` so guest-configured permissions take effect.

Select the optional families in `make menuconfig` before building. Match the
two configuration bits to the hardware so the guest sees the same EVCAP.

| XSAI configuration | CUSTOM_EVU_MATRIX_OPERANDS (bit 36) | CUSTOM_EVU_PACKED_E4M3_PRODUCT (bit 37) |
|---|---|---|
| DefaultExternalVectorMatrixConfig | n | n |
| MatrixOperandExternalVectorMatrixConfig | y | n |
| PackedE4M3ExternalVectorMatrixConfig | y | y |

An EVU build needs SoftFloat with `bf16_to_f64` and `f64_to_bf16`.
A fresh EVU build checks out the pinned revision in `scripts/softfloat.mk`.
For a pre-existing older checkout, follow the build diagnostic to update
SoftFloat and rebuild its archive.

## Difftest interface

The reference executes synchronously by default. XSAI difftest enables
asynchronous mode with `difftest_evu_set_async(true)` before execution.
The reference queues architectural effects at scalar retirement, compares
each physical store address, byte mask and payload, then checks the PC,
instruction, flags, exception and saturation at ordered completion.
Drain events publish accumulated asynchronous status. Dedicated APIs expose
committed VRF data, its valid-register bitmap and the 13-word EVU CSR
snapshot. The scalar register-copy layout is shared with ordinary XSAI.
The legacy NEMU checkpoint format accepts the EVU only in its reset state.
Turning off MEVSTATE preserves previously written registers, configuration
and flags. In-process difftest replay saves the VRF, defined registers and
pending commands, including partially observed stores. Run the host regression
with `--snapshot` after the shared object path to exercise rollback.

For an arithmetic trace, run the host regression with one of the following
argument pairs after the shared object path. Output paths are chosen by the
caller.

| Arguments | Records |
|---|---|
| `--rvv-math FILE` | Math, estimates, conversion and narrowing |
| `--bf16-arithmetic FILE` | Packed BF16 arithmetic and exception flags |
| `--lowp FILE` | Low-precision conversion with tails, scales and illegal encodings |
| `--blocks FILE` | Block amax and pack |
| `--replay FILE` | Read a softmax RTL trace and check completion, stores and VRF |

A single output path after the shared object writes the softmax reference
trace. `--slide` runs the scalar-offset slide cases alone.
