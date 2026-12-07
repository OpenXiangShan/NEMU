# NEMU

## About NEMU

NEMU(NJU Emulator) is a simple but complete full-system emulator designed for teaching purpose.
Originally it supports x86, mips32, riscv64, and riscv32.
**This repo only guarantees the support for riscv64**.

The main features of NEMU include
* a small monitor with a simple debugger
  * single step
  * register/memory examination
  * expression evaluation without the support of symbols
  * watch point
  * differential testing against reference design (e.g. QEMU)
  * snapshot
* CPU core with support of most common ISAs
  * x86
    * real mode is not supported
    * x87 floating point instructions are not supported
  * mips32
    * CP1 floating point instructions are not supported
  * riscv32
    * only RV32IM
  * riscv64
    * rv64gcbhk currently
    * rv64gcbhkv in the near future
* memory
* paging
  * TLB is optional (but necessary for mips32)
  * protection is not supported for most ISAs, but PMP is supported for riscv64
* interrupt and exception
  * protection is not supported
* 5 devices
  * serial, timer, keyboard, VGA, audio
  * most of them are simplified and unprogrammable
* 2 types of I/O
  * port-mapped I/O and memory-mapped I/O

### What is NOT supported

- Cannot directly run an ELF
  * GEM5's System call emulation is not supported.([What is system call emulation](https://stackoverflow.com/questions/48986597/when-to-use-full-system-fs-vs-syscall-emulation-se-with-userland-programs-in-gem))
  * QEMU's User space emulation is not supported.([What is user space emulation](https://www.qemu.org/docs/master/user/main.html))
- Checkpoint is not compatible with GEM5's SE checkpoints or m5 checkpoints.
  * Cannot produce GEM5's SE checkpoints or m5 checkpoints
  * Cannot run GEM5's SE checkpoints or m5 checkpoints
- Recommend NOT to produce a checkpoint in M-mode

### Please DO NOT

- Please don't run SimPoint bbv.gz with NEMU, XS-GEM5, or XiangShan processor, because it is not bootable
- Please don't make a new issue without reading the doc
- Please don't make a new issue without searching in issue list
- Please don't make a new issue about building Linux in NEMU's issue list,
plz head to [XiangShan doc](https://github.com/OpenXiangShan/XiangShan-doc/issues?q=is%3Aissue)


## The role of NEMU in XiangShan ecosystem

NEMU plays the following roles in XiangShan ecosystem:
- In reference mode, NEMU is the golden model of XiangShan processor (paper:
[MINJIE](https://ieeexplore.ieee.org/document/9923860/),
code to adapt NEMU with XiangShan:[Difftest](https://github.com/OpenXiangShan/difftest))
- In standalone mode, NEMU is able to produce SimPoint BBVs and checkpoints for XS-GEM5 and XiangShan processor.
- In standalone mode, NEMU can also be used as a profiler for large programs.


## Workflows: How to use NEMU in XiangShan

### Run in reference mode
NEMU can be used as a reference design
to validate the correctness of XiangShan processor or XS-GEM5.
Typical workflow is as follows.
Concrete instructions are described in Section [build-NEMU-as-ref](#build-nemu-as-reference-design).

```mermaid
graph TD;
build["Build NEMU in reference mode"]
so[/"./build/riscv64-nemu-interpreter-so"/]
cosim["Run XS-GEM5 or XiangShan processor, turn on difftest, specify riscv64-nemu-interpreter-so as reference design"]

build-->so
so-->cosim
```

### Run in standalone mode without checkpoint

The typical flow for running workloads is similar for [NEMU](https://github.com/OpenXiangShan/NEMU/),
[XS-GEM5](https://github.com/OpenXiangShan/GEM5),
and [XiangShan processor](https://github.com/OpenXiangShan/XiangShan).
All of them only support full-system simulation.
To prepare workloads for full-system simulation, users need to either build a [baremetal app](#run-baremetal-app) or
[running user programs in an operating system](#run-opensbi-and-linux).

```mermaid
graph TD;
am["Build a baremetal app with AM"]
linux["Build a Linux image containing user app"]
baremetal[/"Image of baremetal app or OS"/]
run["Run image with NEMU, XS-GEM5, or XiangShan processor"]

am-->baremetal
linux-->baremetal
baremetal-->run
```


### Run in standalone to produce checkpoints

Because most of the enterprise users and researchers are more interested in running larger workloads,
like SPECCPU, on XS-GEM5 or XiangShan processor.
To reduce the simulation time of detailed simulation, NEMU serves as a checkpoint producer.
The flow for producing and running checkpoints is as follows.
The detailed instructions for each step is described in Section [Howto](#howto).

```mermaid
graph TD;
linux["Build a Linux image containing NEMU trap app and user app"]
bin[/"Image containing Linux and app"/]
profiling["Boot image with NEMU with SimPoint profiling"]
bbv[/"SimPoint BBV, a .gz file"/]
cluster["Cluster BBV with SimPoint"]
points[/"SimPoint sampled points and weights"/]
take_cpt["Boot image with NEMU to produce checkpoints"]
checkpoints[/"Checkpoints, several .gz files of memory image"/]
run["Run checkpoints with XS-GEM5 or XiangShan processor"]

linux-->bin
bin-->profiling
profiling-->bbv
bbv-->cluster
cluster-->points
points-->take_cpt
take_cpt-->checkpoints
checkpoints-->run

```

## Howto

### Install dependencies

Because different distributions have different package management tools, the installation commands are different.
For Ubuntu, users can install the dependencies with the following command:
```bash
apt install build-essential man gcc gdb git libreadline-dev libsdl2-dev zstd libzstd-dev
```

### Use NEMU as reference design

#### Build reference.so

To build NEMU as reference design, run
``` bash
make xxx-ref_defconfig
make -j
```
`./build/riscv64-nemu-interpreter-so` is the reference design.

The named configurations live in `configs/` (see
[configs/README.md](configs/README.md)). XS/KMH targets compose the shared
`xs/base.config`, a `xs/kmh/v2/base.config` or `xs/kmh/v3/base.config` version
layer, and a `xs/dut.config` or `xs/ref.config` runtime layer. REF targets also
apply the matching `xs/kmh/v2/ref.config` or `xs/kmh/v3/ref.config`; feature
fragments and local settings follow.

The base contains common ISA, machine and build settings. The DUT layer adds
standalone execution settings; REF adds shared-reference runtime settings.
Neither runtime layer duplicates symbols from the base.
The shared REF layer contains only settings common to both versions; each
version's REF layer owns its differing values.

`riscv64-xs_defconfig` is the standalone mainline/V3 target;
`riscv64-xs-ref_defconfig` is its shared reference target.
`riscv64-xs-kmhv2_defconfig` and `riscv64-xs-kmhv2-ref_defconfig` select V2.
Checkpoint, FPGA and other specialized machines retain separate profiles.
All public target names are unchanged.

Run `make menuconfig` to edit a configuration interactively and
`make savedefconfig` to save it as a single-file `configs/defconfig`.

For the XSAI external vector unit, build `riscv64-xs-evu-ref_defconfig`.
See the [EVU reference](tools/evu-ref-test/README.md) for capability settings
and the instruction regression.

#### Cosimulation

To test XS-GEM5 against NEMU, refer to [the doc of XS-GEM5 Difftest](https://github.com/OpenXiangShan/GEM5?tab=readme-ov-file#difftest-with-nemu).

To test XiangShan processor against NEMU, run
``` bash
./emu \
  -i test_workload.bin \
  --diff $NEMU_HOME/build/riscv64-nemu-interpreter-so \
  2> perf.out
```
Details can be found in [the tutorial of XiangShan](https://xiangshan-doc.readthedocs.io/zh-cn/latest/tutorials/rvsc23/).

### Workloads

As described in [the workflow](#run-in-standalone-mode-without-checkpoint), NEMU either takes a baremetal app or
an operating system image as input.

For baremetal apps, [Abstract Machine](https://github.com/OpenXiangShan/nexus-am) is a light-weight baremetal library.
Common simple apps like coremark and dhrystone can be built with Abstract Machine.

For building operating system images,
Please read [the doc to build Linux](https://xiangshan-doc.readthedocs.io/zh-cn/latest/tools/linux-kernel-for-xs/).

Then modify `NEMU_HOME` and `BBL_PATH` in `$NEMU_HOME/scripts/checkpoint_example/checkpoint_env.sh` and the workload parameter passed to the function in each example script to get started.


### SimPoint profiling and checkpoint

Please read [the doc to generate checkpoint](https://xiangshan-doc.readthedocs.io/zh-cn/latest/tools/simpoint/)

### Run a checkpoint with XS-GEM5 or XiangShan processor

Run a checkpoint with XiangShan processor

```bash
./build/emu -i /path/to/a/checkpoint.gz
```

Run checkpoints with XS-GEM5: [the doc to run XS-GEM5](https://github.com/OpenXiangShan/GEM5?tab=readme-ov-file#run-gem5)

## FAQ

### Why cannot produce a checkpoint in M-mode?

Read the source code of [GCPT restorer](https://github.com/OpenXiangShan/NEMU/blob/master/resource/gcpt_restore/src/restore.S)

Because we restore checkpoint in M mode, and the PC of returning to user mode is stored in EPC register.
This recovery method will break the architecture state (EPC) if the checkpoint is produced in M mode.
In contrast, if the checkpoint is produced in S mode or U mode,
the return process is just like a normal trap return, which will not break the architecture state.

<!-- 因为我们在M mode恢复checkpoint，并且最后跳回用户态的 PC用EPC寄存器存储。
这种恢复手段如果在M mode产生checkpoint会破坏体系结构状态（EPC）。
而如果在S mode和 U mode产生checkpoint，返回过程就像一次普通的中断返回一样，不会破坏体系结构状态。 -->

### Cannot build/run NEMU on cpt-bk or tracing branch

Please use master branch. The checkpoint related code is not merged from tracing branch into master

### How to run a checkpoint with XiangShan processor?

First, make sure you have obtained a checkpoint.gz, not a bbv.gz.
Then, see [the doc to run checkpoints](#run-a-checkpoint-with-xs-gem5-or-xiangshan-processor).

### bbv.gz is empty

First, make sure interval size is smaller than total instruction counter of the application.
Second, it is not necessary to produce checkpoints for small applications with few intervals.

### How to pick an interval size for SimPoint?

Typical sampling interval size used in architecture research is 10M-200M,
while typical warmup interval size is 20M-100M.
It depends on your cache size and use case.
For example, when studying cache's temporal locality, it is better to use a larger interval size (>=50M).

### How long does a 40M simulation take?

The simulation time depends on IPC of the application and the complexity of the CPU model.
For Verilator simulation of XiangShan processor, the simulation time varies **from hours to days**.
For XS-GEM5, the simulation time typically ranges **from 6 minutes to 1 hour**.

### Error when building Linux, riscv-pk, or OpenSBI

First, check [FAQs of building Linux kernel for XiangShan](https://xiangshan-doc.readthedocs.io/zh-cn/latest/tools/linux-kernel-for-xs/)

Then, try to search solution in [issue list of NEMU](https://github.com/OpenXiangShan/NEMU/issues?q=is%3Aissue) and
[issue list of XiangShan doc](https://github.com/OpenXiangShan/XiangShan-doc/issues?q=is%3Aissue).

Finally, if you cannot find a solution, please make a new issue in
[XiangShan doc](https://github.com/OpenXiangShan/XiangShan-doc/issues?q=is%3Aissue).
