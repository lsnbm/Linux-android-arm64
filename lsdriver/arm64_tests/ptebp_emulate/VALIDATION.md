# PTEBP CPU and target validation

This directory keeps the instruction-level CPU/emulator comparison and the
test module used to attach the production PTE hook to an external target.
The external `hwbreak_test` binary remains outside the repository.

## CPU comparison

The runner single-steps every instruction in `instruction.txt` on ARM64 with
`ptrace`, then compares the kernel emulator's GPRs, SP, PC, PSTATE, Q0-Q31,
FPCR, FPSR, and 4096-byte memory result.

Run on the local QEMU kernel:

```bash
make qemu VERSION=6.1-Android14 KERNELS_ROOT=/root
```

Run the corpus on a rooted Android device:

```powershell
& .\lsdriver\arm64_tests\run-ptebp-emulate-test-device.ps1 -Serial 2912b4a6
```

Both paths require all cases compared with zero skips and unload the module
after the runner exits.

## External target

Build the target-mode test module and pass the original binary to the device
script:

```powershell
wsl.exe --exec make -C /mnt/e/1.CodeRepository/Android/Kernel/lsdriver/arm64_tests/ptebp_emulate module KCFLAGS=-DPTEBP_TARGET_ONLY
& .\lsdriver\arm64_tests\run-ptebp-target-test-device.ps1 `
	-Serial 2912b4a6 -TargetBinary 'C:\path\to\hwbreak_test'
```

The script runs `--inline-hook-only`, reports the target exit code and monitor
state, then unloads the test module. Add `-Baseline` to run without the monitor.