// ESP32-S31 ROM load-ram entry, UART0 and scratch SRAM. No flash or IDF startup.
#include <stdint.h>
asm(".section .entry,\"ax\"\n.globl entry\nentry:\nli sp,0x2f040000\nli t0,0x6000\ncsrs "
    "mstatus,t0\ncall app_main\n1:j 1b\n.text");
static void serial_char(char c) {
    volatile uint32_t *uart0 = (uint32_t *)0x2038a000;
    while (((uart0[7] >> 16) & 255) >= 64) {
    }
    uart0[0] = c;
}
static void serial_str(const char *s) {
    while (*s)
        serial_char(*s++);
}
static void value(const char *label, unsigned n) {
    char a[11];
    unsigned i = 0;
    serial_str(label);
    do {
        a[i++] = '0' + n % 10;
        n /= 10;
    } while (n);
    while (i)
        serial_char(a[--i]);
}
static uintptr_t words[16] __attribute__((aligned(64)));
enum { samples = 31 };
#define BENCH(id, body)                                                                            \
    static __attribute__((noinline, aligned(32))) unsigned id(void) {                              \
        unsigned elapsed;                                                                          \
        asm volatile(                                                                              \
            ".option push\n.option norvc\n"                                                        \
            "li a2, 64\nli a3, 7\nli a4, 9\nli a5, 11\nli a6, 13\n"                                \
            "li a7, 0x3f800000\nfmv.w.x fa2, a7\nfmv.s fa3, fa2\n"                                 \
            "fmv.s fa4, fa2\nfmv.s fa5, fa2\nfmv.s fa6, fa2\n"                                     \
            "addi a7,a7,11\nmv t0, %[base]\nmv t1, %[base]\nmv t2, %[base]\nmv t3, %[base]\n"      \
            "fence rw,rw\n.balign 16\nrdcycle t4\n"                                                \
            "1:\n.rept 32\n" body "\n.endr\n"                                                      \
            "addi a2, a2, -1\nbnez a2, 1b\n3: rdcycle %[out]\n"                                    \
            "sub %[out], %[out], t4\n.option pop\n"                                                \
            : [out] "=&r"(elapsed)                                                                 \
            : [base] "r"(words)                                                                    \
            : "a2", "a3", "a4", "a5", "a6", "a7", "t0", "t1", "t2", "t3", "t4", "fa2", "fa3",      \
              "fa4", "fa5", "fa6", "memory");                                                      \
        return elapsed;                                                                            \
    }
#define OPS4(op) op " a3,a3,a7\n" op " a4,a4,a7\n" op " a5,a5,a7\n" op " a6,a6,a7"
BENCH(empty, "")
BENCH(add_dep, "add a3,a3,a7")
BENCH(add_4, OPS4("add"))
BENCH(shift_dep, "sll a3,a3,a7")
BENCH(shift_4, OPS4("sll"))
BENCH(sh2add_dep, "sh2add a3,a3,a7")
BENCH(sh2add_4, OPS4("sh2add"))
BENCH(rev_dep, "rev8 a3,a3")
BENCH(mul_dep, "mul a3,a3,a5")
BENCH(mul_4, OPS4("mul"))
BENCH(mul_add, "mul a3,a3,a5\nadd a4,a4,a6")
BENCH(div_u, "divu a3,a7,a4")
BENCH(div_dep, "divu a3,a7,a3")
BENCH(load_dep, "lw t0,0(t0)")
BENCH(load_4, "lw t0,0(t0)\nlw t1,0(t1)\nlw t2,0(t2)\nlw t3,0(t3)")
BENCH(load_use, "lw a3,0(t0)\nadd a4,a4,a3")
BENCH(load_gap1, "lw a3,0(t0)\nadd a5,a5,a7\nadd a4,a4,a3")
BENCH(load_gap2, "lw a3,0(t0)\nadd a5,a5,a7\nadd a6,a6,a7\nadd a4,a4,a3")
BENCH(load_alu, "lw a3,0(t0)\nadd a4,a4,a5")
BENCH(store_4, "sw a3,4(t0)\nsw a4,8(t0)\nsw a5,12(t0)\nsw a6,16(t0)")
BENCH(store_load, "sw a3,4(t0)\nlw a3,4(t0)")
BENCH(branch_nt, "beq a3,a4,2f\n2:")
BENCH(branch_t, "bne a3,a4,2f\nnop\n2:")
BENCH(fadd_dep, "fadd.s fa3,fa3,fa2")
BENCH(fadd_4, "fadd.s fa3,fa3,fa2\nfadd.s fa4,fa4,fa2\nfadd.s fa5,fa5,fa2\nfadd.s fa6,fa6,fa2")
BENCH(fmul_dep, "fmul.s fa3,fa3,fa2")
BENCH(fma_dep, "fmadd.s fa3,fa3,fa2,fa2")
BENCH(fdiv_dep, "fdiv.s fa3,fa3,fa2")

// Compare dependent operands against identical independent instruction mixes.
// words[0] points to itself, so the load-fed conditional branch is not taken.
BENCH(lb_use, "lb a3,0(t0)\nadd a4,a4,a3")
BENCH(lhu_use, "lhu a3,0(t0)\nadd a4,a4,a3")
BENCH(lw_store, "lw a3,0(t0)\nsw a3,16(t0)")
BENCH(lw_store_ind, "lw a3,0(t0)\nsw a4,16(t0)")
BENCH(lw_store_gap, "lw a3,0(t0)\nadd a5,a5,a7\nsw a3,16(t0)")
BENCH(lw_branch, "lw a3,0(t0)\nbeq a3,zero,3f")
BENCH(lw_branch_ind, "lw a3,0(t0)\nbeq a4,zero,3f")
BENCH(lw_branch_gap, "lw a3,0(t0)\nadd a5,a5,a7\nbeq a3,zero,3f")
BENCH(lw_scale, "lw a3,0(t0)\nsh2add a4,a3,a4")
BENCH(lw_mul, "lw a3,0(t0)\nmul a4,a3,a5")
BENCH(mul_use, "mul a3,a6,a7\nadd a4,a4,a3")
BENCH(mul_store, "mul a3,a6,a7\nsw a3,16(t0)")
BENCH(mul_store_ind, "mul a3,a6,a7\nsw a4,16(t0)")
BENCH(store_lw_other, "sw a3,16(t0)\nlw a3,0(t0)")
BENCH(store_lw_gap, "sw a3,16(t0)\nadd a5,a5,a7\nlw a3,16(t0)")
BENCH(clz_dep, "clz a3,a3")
BENCH(ctz_dep, "ctz a3,a3")
BENCH(cpop_dep, "cpop a3,a3")
BENCH(min_dep, "min a3,a3,a7")
BENCH(ror_dep, "ror a3,a3,a4")
BENCH(bext_dep, "bext a3,a3,a4")
BENCH(flw_use, "flw fa3,0(t0)\nfadd.s fa4,fa3,fa2")
BENCH(flw_store, "flw fa3,0(t0)\nfsw fa3,16(t0)")
BENCH(fsgnj_dep, "fsgnj.s fa3,fa3,fa2")
BENCH(fmin_dep, "fmin.s fa3,fa3,fa2")
BENCH(fcvt_pair, "fcvt.s.w fa3,a3\nfcvt.w.s a3,fa3,rtz")
BENCH(fmv_pair, "fmv.w.x fa3,a3\nfmv.x.w a3,fa3")
BENCH(feq_use, "feq.s a3,fa3,fa2\nadd a4,a4,a3")
BENCH(fclass_use, "fclass.s a3,fa3\nadd a4,a4,a3")
BENCH(fmadd_acc, "fmadd.s fa3,fa2,fa2,fa3")
BENCH(fsqrt_dep, "fsqrt.s fa3,fa3")
BENCH(fdiv_ind, "fdiv.s fa3,fa2,fa2")
BENCH(lw_pair_use, "lw a3,0(t0)\nlw a4,4(t0)\nadd a5,a3,a4")
BENCH(lw_pair_gap, "lw a3,0(t0)\nlw a4,4(t0)\nadd a6,a6,a7\nadd a5,a3,a4")

BENCH(lw_taken, "lw a3,0(t0)\nbne a3,zero,2f\nnop\n2:")
BENCH(lw_taken_ind, "lw a3,0(t0)\nbne a4,zero,2f\nnop\n2:")
BENCH(lb_store, "lb a3,0(t0)\nsb a3,16(t0)")
BENCH(lh_store, "lh a3,0(t0)\nsh a3,16(t0)")
BENCH(lw_store_addr, "lw t1,0(t0)\nsw a4,16(t1)")
BENCH(mul_branch, "mul a3,a6,a7\nbeq a3,zero,3f")
BENCH(alu_branch, "add a3,a6,a7\nbeq a3,zero,3f")
BENCH(fcvt_to_i, "fcvt.w.s a3,fa2,rtz\nadd a4,a3,a7")
BENCH(fcvt_to_f, "fcvt.s.w fa3,a7\nfadd.s fa4,fa3,fa2")
BENCH(fmv_to_i, "fmv.x.w a3,fa2\nadd a4,a3,a7")
BENCH(fmv_to_f, "fmv.w.x fa3,a7\nfadd.s fa4,fa3,fa2")
BENCH(flw_gap, "flw fa3,0(t0)\nadd a4,a4,a5\nfadd.s fa4,fa3,fa2")
BENCH(flw_gap2, "flw fa3,0(t0)\nadd a4,a4,a5\nadd a5,a5,a6\nfadd.s fa4,fa3,fa2")
BENCH(lw_store_seq, "lw a3,0(t0)\nlw a4,4(t0)\nsw a3,16(t0)\nsw a4,20(t0)")
BENCH(lw_store_split, "lw a3,0(t0)\nsw a3,16(t0)\nlw a4,4(t0)\nsw a4,20(t0)")
BENCH(fadd_store, "fadd.s fa3,fa2,fa2\nfsw fa3,16(t0)")

static void measure(const char *name, unsigned (*probe)(void), unsigned width) {
    unsigned elapsed[samples];
    (void)probe();
    for (unsigned i = 0; i < samples; i++) {
        unsigned v = probe(), j = i;
        while (j && elapsed[j - 1] > v) {
            elapsed[j] = elapsed[j - 1];
            --j;
        }
        elapsed[j] = v;
    }
    serial_str("S31 op=");
    serial_str(name);
    value(" width=", width);
    value(" min=", elapsed[0]);
    value(" median=", elapsed[samples / 2]);
    value(" p90=", elapsed[27]);
    serial_str("\r\n");
}
#define RUN(name, count) measure(#name, name, count)
void app_main(void) {
    words[0] = (uintptr_t)words;
    for (volatile int j = 0; j < 2000000; ++j) {
    } // Allow the serial loader to return.
    serial_str("S31 RAM groups=2048 samples=31\r\n");
    RUN(empty, 0);
    RUN(add_dep, 1);
    RUN(add_4, 4);
    RUN(shift_dep, 1);
    RUN(shift_4, 4);
    RUN(sh2add_dep, 1);
    RUN(sh2add_4, 4);
    RUN(rev_dep, 1);
    RUN(mul_dep, 1);
    RUN(mul_4, 4);
    RUN(mul_add, 2);
    RUN(div_u, 1);
    RUN(div_dep, 1);
    RUN(load_dep, 1);
    RUN(load_4, 4);
    RUN(load_use, 2);
    RUN(load_gap1, 3);
    RUN(load_gap2, 4);
    RUN(load_alu, 2);
    RUN(store_4, 4);
    RUN(store_load, 2);
    RUN(branch_nt, 1);
    RUN(branch_t, 1);
    RUN(fadd_dep, 1);
    RUN(fadd_4, 4);
    RUN(fmul_dep, 1);
    RUN(fma_dep, 1);
    RUN(fdiv_dep, 1);
    RUN(lb_use, 2);
    RUN(lhu_use, 2);
    RUN(lw_store, 2);
    RUN(lw_store_ind, 2);
    RUN(lw_store_gap, 3);
    RUN(lw_branch, 2);
    RUN(lw_branch_ind, 2);
    RUN(lw_branch_gap, 3);
    RUN(lw_scale, 2);
    RUN(lw_mul, 2);
    RUN(mul_use, 2);
    RUN(mul_store, 2);
    RUN(mul_store_ind, 2);
    RUN(store_lw_other, 2);
    RUN(store_lw_gap, 3);
    RUN(clz_dep, 1);
    RUN(ctz_dep, 1);
    RUN(cpop_dep, 1);
    RUN(min_dep, 1);
    RUN(ror_dep, 1);
    RUN(bext_dep, 1);
    RUN(flw_use, 2);
    RUN(flw_store, 2);
    RUN(fsgnj_dep, 1);
    RUN(fmin_dep, 1);
    RUN(fcvt_pair, 2);
    RUN(fmv_pair, 2);
    RUN(feq_use, 2);
    RUN(fclass_use, 2);
    RUN(fmadd_acc, 1);
    RUN(fsqrt_dep, 1);
    RUN(fdiv_ind, 1);
    RUN(lw_pair_use, 3);
    RUN(lw_pair_gap, 4);
    RUN(lw_taken, 2);
    RUN(lw_taken_ind, 2);
    RUN(lb_store, 2);
    RUN(lh_store, 2);
    RUN(lw_store_addr, 2);
    RUN(mul_branch, 2);
    RUN(alu_branch, 2);
    RUN(fcvt_to_i, 2);
    RUN(fcvt_to_f, 2);
    RUN(fmv_to_i, 2);
    RUN(fmv_to_f, 2);
    RUN(flw_gap, 3);
    RUN(flw_gap2, 4);
    RUN(lw_store_seq, 4);
    RUN(lw_store_split, 4);
    RUN(fadd_store, 2);
    // Standard counters are checked independently of the timed kernels.
    serial_str("S31 timing complete\r\n");
    for (volatile int j = 0; j < 400000; ++j) {
    }
    unsigned i0, i1;
    asm volatile("csrr %0,minstret\n.rept 128\naddi zero,zero,0\n.endr\ncsrr %1,minstret"
                 : "=&r"(i0), "=&r"(i1)::"memory");
    value("S31 instret_delta=", i1 - i0);
    serial_str("\r\nS31 done\r\n");
    for (;;) {
    }
}
