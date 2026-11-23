/* Static disassembly engine for the F9 view (capstone, x86-64 and
 * x86-32, read-only).
 *
 * x86-32 (ElfFile.arch ELF_ARCH_X86_32): capstone runs in 32-bit mode.
 * Same seeds and recursive descent. A few registers are followed along
 * each path (values from mov / lea / add / sub / pop, the return address
 * of a get-pc thunk `mov r, [esp]; ret` or of `call $+5; pop r`), so that
 * `call / jmp [abs32]` and `[GOT base + disp]` get their slot as target
 * (imports through the GOT, no-return names). `main` is the last value
 * pushed before the call to __libc_start_main: `push imm32` (non-PIE),
 * `push [ebx + main@GOT]` (the slot read with its relocation, PIE), or a
 * pushed `lea r, [ebx + X]` (static PIE: __wrap_main, whose `jmp main` is
 * followed); it must be executable and pass the FN_CODEPTR checks. In a
 * non-PIE executable, `push imm32`, `mov r32, imm32` and `lea r, [abs32]`
 * whose value lies in executable code are code pointers (FN_CODEPTR, same
 * checks as a lea target). `call $+5` is not a call to a function. The
 * prologue and tail-call scans use the 32-bit patterns. Strong: endbr32,
 * push ebp; mov ebp, esp, the stack realignment `lea r, [esp + d8]; and
 * esp, -N` (main, AVX code), the PIC entry `call <get-pc thunk>; add r,
 * imm32` (or `call $+5; pop r; add`) unless right after a push / mov
 * ebp, esp / sub or and esp. Weak, 16-aligned after padding only: push
 * ebp / ebx / esi / edi or sub esp, imm, and the first instructions
 * (up to a branch, at most 8) must read none of ebx, esi, edi, ebp other
 * than to save it (pushed before being written, ebp first) until an
 * `and esp`, and the path probed must not jump into the middle of code
 * already decoded (a switch case jumping back into its function: 32-bit
 * jump tables are not read, their cases stay in the gaps).
 *
 * x86-32 relocations: the Elf32_Rel tables (.rel.dyn, .rel.plt, any
 * allocated SHT_REL section; without a section table DT_REL and DT_JMPREL)
 * are read here, elfload keeping only RELATIVE words and imports: the
 * implicit addend A is the word at r_offset, S the .dynsym value of a
 * defined symbol. RELATIVE (A), R_386_32 (S + A), GLOB_DAT / JMP_SLOT (S)
 * and GOTOFF (S + A) give the word a slot will hold; those landing in
 * executable code are code pointers in data (vtables, callback tables,
 * init / fini arrays, `fp = func` in a PIE or shared object), checked as
 * described under "Code pointers in data" (4-byte runs) and taken as
 * FN_CODEPTR. An R_386_PC32 / PLT32 on the rel32 of a call / jmp / jcc
 * (text relocation of a non-PIC shared object) gives it its real target
 * S + A + 4. GOTPC (the GOT base), imports and other types give nothing.
 * The raw words of a non-PIE executable are not read in 32-bit.
 *
 * x86-32 GOT base: a register is an address when it comes from the pc
 * (get-pc thunk `mov r, [esp]; ret` found by its bytes, stripped or not,
 * or `call $+5; pop r`) or from a relocated word, plus or minus constants.
 * When it holds the GOT base (DT_PLTGOT, else .got.plt; any address
 * outside the code when neither exists), `lea r, [base + X@GOTOFF]` and
 * the relocated word read by `mov / push / call / jmp [base + X@GOT]` are
 * code pointers (FN_CODEPTR, codeptr_ok) when they lie in executable code;
 * `push [ebx + main@GOT]` before __libc_start_main reads its slot the
 * same way. The registers holding the GOT base are carried across direct
 * jmp / jcc to the blocks not walked yet (those all the jumps seen so far
 * agree on, at most 2^20 targets). Not followed: a GOT base reloaded from
 * the stack.
 *
 * x86-32 PLT: the stubs elfload maps from the .plt* sections are kept;
 * the R_386_JMP_SLOT slots left without a stub (no section table, or a
 * JMP_SLOT on a symbol the file defines: a self call through the PLT)
 * get one from a `jmp [slot]` (ff 25, non-PIC) / `jmp [ebx + slot - GOT]`
 * (ff a3, PIC), after endbr32 (.plt.sec, 16-aligned, the slot's lazy
 * word pointing to an `endbr32; push` entry) or not (followed by the lazy
 * `push imm32; jmp rel32`, or the lazy word is the stub + 6), in the
 * .plt* sections, or in every executable mapping without a section
 * table. A stub is named after the import, or the defined symbol, + @plt.
 *
 * Recursive descent from the entry point, the function symbols, the
 * constructors / destructors (DT_INIT, .init_array...) and the PLT stubs:
 * direct calls start new functions, direct jmp/jcc are followed, ret,
 * indirect jmp, hlt/ud2/int3 and `call` to a no-return function (exit,
 * abort, __stack_chk_fail...) end the path. `main` is taken from the
 * `rdi` argument of the call to __libc_start_main (x86-64). Code nothing
 * points to is then looked for in the gaps with prologue patterns
 * (endbr64, push rbp; mov rbp, rsp...).
 *
 * Code pointers: a `lea reg, [rip+X]` whose X lies in executable code
 * (a callback given to qsort / signal / pthread_create...) makes X a
 * function (FN_CODEPTR) and a new root of the work list, once the code
 * already reachable has been walked, and only if X is not inside an
 * instruction already decoded and a linear decode from it is clean.
 *
 * Code pointers in data (callback tables, vtables, `fp = func`): the
 * relocated words of a PIE / shared object (RELATIVE, RELR: the addend
 * is the target; x86-32: see "x86-32 relocations"), or (x86-64) the
 * 8-aligned words of .data, .data.rel.ro, .rodata
 * and .init_array of a non-PIE executable (its non-executable mappings
 * when there is no section table; import GOT slots are skipped). A
 * target must lie in executable code (with a section table: an
 * executable section other than .plt*), not inside an instruction
 * already decoded nor in code reached by falling through, and decode
 * cleanly (same probe as FN_CODEPTR). It also needs a function-start
 * sign: strong (16-byte alignment, endbr64 / push rbp; mov rbp, rsp) or,
 * for a relocated word only (a raw word may be an integer), weak
 * (padding or the end of a decoded path just before it). A run of
 * consecutive code pointers (8 bytes apart, 4 in 32-bit) is a table of
 * functions when 3/4 of its entries show such a sign, and its entries
 * need none of their own;
 * otherwise (likely a switch table) the run gives nothing. A run read
 * by a decoded indexed jump (`jmp [r+i*8]`, or `mov r2, [r+i*8]` then
 * `jmp r2`, r from `lea [rip+X]` / `mov r, X`) is a switch table and is
 * skipped. Accepted targets become FN_DATAPTR functions (FN_CODEPTR in
 * 32-bit), explored at
 * once, lone pointers first, after the lea code pointers and before the
 * prologue scan. One is dropped at the end if code decoded later reads
 * its table by such a jump or falls through into it (its instructions
 * stay decoded).
 *
 * Jump tables (switch), read along a path (registers followed from its
 * start, and across a direct jmp to code not decoded yet, the next path
 * walked): absolute, `jmp [T + i*8]` or `mov r, [T + i*8]; jmp r`;
 * relative (PIE, hand-written asm), `movsxd r, dword [T + i*4]; add r,
 * T; jmp r` (or `lea r2, [T + r]`), each case at T + entry. The number
 * of entries is known when the index was bounded on the path: `cmp i,
 * imm; ja` (imm + 1), `jae` (imm), `and i, imm` (imm + 1). A table is
 * read once the work list is empty (those of a known size first), from
 * T on, in the data holding T (with a section table: a file-backed
 * non-code section, .rodata even in an R+X segment; without: a
 * non-executable mapping), as 8-byte words (relocations applied) or
 * int32 offsets. Reading stops after the known number of entries, else
 * at the start of the next table known and, for int32 offsets, at the
 * next address of data taken by a `lea r64, [rip+X]` byte pattern
 * anywhere in the code (the offsets of the next table, read from the
 * wrong base, would still land in code); and at the first entry that
 * is not a case: outside the function of the jmp as known then (last
 * function start <= jmp to the next one or the end of its symbol,
 * within the jmp's section, at most 256 KiB away), outside an
 * executable section or in .plt*, inside an instruction already
 * decoded, or not decoding cleanly; and after 4096 entries. Each case
 * is code of that function (pushed, not a new function) and is walked
 * before the next entry is checked; the owners follow the jmp -> case
 * edges. A table ends where the next table read starts. njtab counts
 * the distinct tables read. Not followed: address arithmetic (`shl; add
 * r, T; mov r, [r]` at -O0 with -fjump-tables).
 *
 * Tail calls: a direct jmp or jcc to the start of another function
 * counts as one of its callers (ncallers), like a call; its target is
 * queued like any jmp target (not decoded twice). A jmp to its own
 * function's start is a loop, not counted. A jmp / jcc target nothing
 * else marks becomes a function (FN_PROLOGUE) only when it shows a
 * prologue, nothing falls through into it, and a function start lies
 * between the jmp and it (a switch case tail-calling a function called
 * from nowhere else); otherwise it stays code of the jmp's function.
 *
 * No-return functions: by name (exit, abort, __stack_chk_fail...), then
 * inferred once the code is decoded: no path from the start reaches a
 * ret, an indirect jmp other than a switch, or a function that may
 * return. Calls to them become DI_NORET (the code after them is still
 * decoded when this was not known while walking).
 *
 * Owners: each instruction goes to the function reaching it (fall-
 * through, jumps, switch cases, never entering another function's
 * start) across the fewest calls that may not return, then to the
 * lowest one; the code after a no-return call comes last. .cold parts
 * (`f.cold` symbols, and in a stripped binary the blocks f jumps to
 * outside its body) belong to f: a .cold symbol is not a function of
 * its own. DisFunc.cold / cold_size give the longest run of a function's
 * instructions outside [addr, addr + size).
 *
 * PE files (see elfload.h, peload.h): the .pdata function starts are
 * seeds too (FN_PDATA), the TLS callbacks (PE32 and PE32+) are the
 * ctors, an import thunk is named after its import and its IAT slot
 * "dll!name"; `main` is the first direct call after the CRT has fetched
 * argc / argv / envp (__p___argc, _get_initial_narrow_environment,
 * __p___initenv...). PE32+ .pdata (pe_pdata, checked): a function entry
 * gives its function the exact size EndAddress - BeginAddress; a chained
 * entry (fragment) is queued as code, never a function: its code goes to
 * the root function of its chain (by flow, else attached to it), so it
 * is that function's .cold part (an int3 / nop run past the end is not).
 * No guessed start (call, code pointer, prologue, tail call) is taken
 * inside a .pdata range other than at a function entry: such an address
 * is queued as code. Then, once the seeds are walked and before the code
 * pointers and the guesses: the language handlers of UNWIND_INFO (x64)
 * and the SafeSEH handlers of the load config (x86) as FN_SEH, the CFG
 * function table entries as FN_GUARD, each one checked like a lea target
 * (codeptr_ok). The reliable kinds rank before FN_CALL (a guess never
 * replaces them, nor does dataptr_recheck drop them).
 *
 * Not done yet: `mov reg, imm` code pointers outside rdi (x86-64), exception
 * landing pads (found by the prologue scan as functions of their own:
 * .eh_frame is not read).
 *
 * An address is never decoded twice, decoding never leaves the
 * executable mappings, and the work done is bounded by DA_MAX_*: a
 * trapped or packed binary gives a partial result (capped = true).
 *
 * Only the instruction boundaries are kept; the text of an instruction is
 * decoded again when it is shown. No curses here. */
#ifndef DISASM_H
#define DISASM_H

#include "elfload.h"

/* DisInsn.flags */
#define DI_CALL     0x01
#define DI_JUMP     0x02           /* unconditional jmp                  */
#define DI_COND     0x04           /* conditional branch (jcc, loop...)  */
#define DI_RET      0x08
#define DI_TARGET   0x10           /* something branches here            */
#define DI_INDIRECT 0x20           /* call/jmp through a register/memory */
#define DI_STOP     0x40           /* hlt, ud2, int3                     */
#define DI_NORET    0x80           /* call to a no-return function       */

#define DA_NOFUNC   UINT32_MAX     /* DisInsn.func: no owner             */

/* analysis limits (a hit sets Disasm.capped) */
#define DA_MAX_INSNS   4000000u    /* decoded instructions               */
#define DA_MAX_QUEUE   1000000u    /* pending addresses in the work list */
#define DA_MAX_FUNCS   500000u     /* functions                          */

typedef struct {
    uint64_t addr;
    uint64_t target;               /* branch/call target, rip-relative or
                                      code-pointer reference, 0 if none   */
    uint32_t func;                 /* index in Disasm.fn, DA_NOFUNC       */
    uint8_t  len;
    uint8_t  flags;
} DisInsn;

/* where a function name comes from, best first */
enum { FN_SYMTAB, FN_DYNSYM, FN_PLT, FN_ENTRY, FN_MAIN, FN_CTOR,
       FN_PDATA,                   /* PE: start in the .pdata table       */
       FN_CALL,
       FN_CODEPTR,                 /* address taken by lea [rip+X]       */
       FN_DATAPTR,                 /* code pointer stored in data (less
                                      sure than FN_CODEPTR)              */
       FN_PROLOGUE,
       /* PE, from the exception / load config tables (added last to keep
        * the numbers above; ranked after FN_PDATA, before FN_CALL) */
       FN_SEH,                     /* exception handler: UNWIND_INFO
                                      (x64), SafeSEH table (x86)          */
       FN_GUARD };                 /* CFG function table (GuardCF)       */

typedef struct {
    uint64_t addr, size;           /* size: from the symbol, else extent  */
    uint64_t cold, cold_size;      /* its part outside [addr, addr + size)
                                      (.cold, error paths), 0 if none     */
    uint32_t ninsn, ncallers;
    char    *name;
    uint8_t  kind;                 /* FN_*                                */
    bool     noreturn;
    bool     exported;
} DisFunc;

typedef struct {
    ElfFile   elf;
    size_t    cs;                  /* capstone handle (csh)               */
    bool      att;                 /* AT&T syntax instead of Intel        */

    DisInsn  *ins;  size_t nins;   /* sorted by address                   */
    DisFunc  *fn;   size_t nfn;    /* sorted by address                   */

    size_t    nbad;                /* undecodable / overlapping starts    */
    size_t    njtab;               /* jump tables read                    */
    size_t    code_bytes;          /* executable bytes in the file        */
    bool      capped;              /* a DA_MAX_* limit was reached        */
} Disasm;

/* Loads `path` and runs the analysis. false + err when the file cannot
 * be used (not ELF, malformed, not x86-64, capstone failure...). */
bool da_analyze(Disasm *d, const char *path, char *err, size_t esz);
void da_free(Disasm *d);
const char *da_capstone_version(char *buf, size_t sz);

/* lookups: index or -1 */
long da_insn_at(const Disasm *d, uint64_t addr);          /* exact start      */
long da_insn_floor(const Disasm *d, uint64_t addr);       /* last start <= addr */
long da_func_at(const Disasm *d, uint64_t addr);          /* exact start      */
long da_func_named(const Disasm *d, const char *name);
/* function holding addr: the owner of the instruction covering it, else
 * the function whose [addr, addr + size) range contains it */
long da_func_containing(const Disasm *d, uint64_t addr);

/* name for an address: function, import (by PLT stub or GOT slot), or
 * symbol (+offset); NULL when none */
const char *da_name_for(const Disasm *d, uint64_t addr, char *buf, size_t sz);
/* the printable C string at va (not in code), quoted and escaped, as the
 * comments of da_format show it; false: none */
bool da_string_at(const Disasm *d, uint64_t va, char *out, size_t osz);

/* Text of instruction i: mnemonic, operands (branch targets replaced by
 * their names) and a comment (target name, string, pointed data...). */
void da_format(const Disasm *d, size_t i, char *mnem, size_t msz,
               char *ops, size_t osz, char *cmt, size_t csz);
void da_set_att(Disasm *d, bool att);

/* ─── linear wrapper (v1) ──────────────────────────────────────────
 * Plain linear sweep of a byte range, no analysis. The caller loads
 * d->elf itself (elf_load) and keeps ownership of it: da_close only
 * releases the capstone context. */

#define DA_LINEAR_MAX  (1u << 20)  /* longest range accepted, in bytes   */

typedef struct {
    uint64_t addr;
    uint8_t  len;                  /* 1..15                               */
    uint8_t  bytes[16];            /* the first `len` bytes are valid     */
    bool     bad;                  /* not decodable: shown as "db 0x.."   */
    char     mnem[32];
    char     ops[160];
    /* numbers in the operands, for their decimal value: the last
     * immediate (not a branch target), sign-extended, imm_size its bytes
     * (0: none); the displacement of a memory operand with a base or index
     * register other than rip (has_disp) */
    int64_t  imm, disp;
    uint8_t  imm_size;
    bool     has_disp;
} DisLine;

/* capstone x86, Intel syntax, instruction details on: 32-bit mode when
 * d->elf.arch is ELF_ARCH_X86_32 (load d->elf first), else 64-bit.
 * Only d->cs and d->att are touched. */
bool da_open(Disasm *d, char *err, size_t esz);
void da_close(Disasm *d);                 /* safe twice / when not open */

/* Disassembles [va, va + n) linearly with the bytes from elf_va_ptr.
 * *out is one malloc'ed block (free with da_lines_free, which is free;
 * it may be realloc'ed), *count lines. The sweep
 * stops early at the first byte that is not file-backed (bss, gap
 * between segments); an instruction is never read past the end of the
 * range nor across two mappings. false + err if the range is empty, too
 * long, overflows, starts unmapped, or memory runs out. */
bool da_linear(const Disasm *d, uint64_t va, size_t n,
               DisLine **out, size_t *count, char *err, size_t esz);
void da_lines_free(DisLine *lines);

#endif
