/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* RISC-V processor register definitions. */

#ifndef __RISCV_CONTEXT_H_INCLUDED
#define __RISCV_CONTEXT_H_INCLUDED

#ifndef __PLATFORM_H_INCLUDED
#include <sys/platform.h>
#endif

typedef struct riscv_cpu_registers {
    uint64_t gpr[32]; /* x0 - x31 */
    uint64_t pc;      /* Program counter */
    uint64_t sstatus; /* Saved sstatus (SPP, SPIE, etc.) */
} RISCV_CPU_REGISTERS;

/* Register names (ABI) */
#define RISCV_REG_ZERO 0 /* Always returns 0 */
#define RISCV_REG_RA 1   /* Return address   */
#define RISCV_REG_SP 2   /* Stack pointer    */
#define RISCV_REG_GP 3   /* Global pointer   */
#define RISCV_REG_TP 4   /* Thread pointer   */
#define RISCV_REG_T0 5   /* Temporary 0      */
#define RISCV_REG_T1 6   /* Temporary 1      */
#define RISCV_REG_T2 7   /* Temporary 2      */
#define RISCV_REG_FP 8   /* Frame pointer    */
#define RISCV_REG_S1 9   /* Saved register 1 */

#define RISCV_REG_A0 10 /* Arg / retval 0   */
#define RISCV_REG_A1 11 /* Arg / retval 1   */
#define RISCV_REG_A2 12 /* Arg 2            */
#define RISCV_REG_A3 13 /* Arg 3            */
#define RISCV_REG_A4 14 /* Arg 4            */
#define RISCV_REG_A5 15 /* Arg 5            */
#define RISCV_REG_A6 16 /* Arg 6            */
#define RISCV_REG_A7 17 /* Arg 7            */

#define RISCV_REG_S2 18  /* Saved register 2 */
#define RISCV_REG_S3 19  /* Saved register 3 */
#define RISCV_REG_S4 20  /* Saved register 4 */
#define RISCV_REG_S5 21  /* Saved register 5 */
#define RISCV_REG_S6 22  /* Saved register 6 */
#define RISCV_REG_S7 23  /* Saved register 7 */
#define RISCV_REG_S8 24  /* Saved register 8 */
#define RISCV_REG_S9 25  /* Saved register 9 */
#define RISCV_REG_S10 26 /* Saved register 10 */
#define RISCV_REG_S11 27 /* Saved register 11 */

#define RISCV_REG_T3 28 /* Temporary 3      */
#define RISCV_REG_T4 29 /* Temporary 4      */
#define RISCV_REG_T5 30 /* Temporary 5      */
#define RISCV_REG_T6 31 /* Temporary 6      */

typedef struct riscv_fpu_registers {
    uint64_t fpr[32];
    uint64_t fcsr; /* fflags, frm */
    uint64_t pad;  /* 272 bytes: a multiple of FPUDATA_ALIGN */
} RISCV_FPU_REGISTERS;

typedef struct riscv_alt_registers {
    /* Currently don't use any alternative registers */
    uint64_t dummy;
} RISCV_ALT_REGISTERS;

typedef struct riscv_perf_registers {
    /* Currently don't use any performance registers */
    uint64_t dummy;
} RISCV_PERF_REGISTERS;

typedef struct {
    RISCV_CPU_REGISTERS cpu;
    RISCV_FPU_REGISTERS fpu;
} mcontext_t;

#endif /* __RISCV_CONTEXT_H_INCLUDED */
