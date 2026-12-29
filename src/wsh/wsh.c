/**
*
* Witchcraft Compiler Collection
*
* Author: Jonathan Brossard - endrazine@gmail.com
*
*******************************************************************************
* The MIT License (MIT)
* Copyright (c) 2016-2026 Jonathan Brossard
*
* Permission is hereby granted, free of charge, to any person obtaining a copy
* of this software and associated documentation files (the "Software"), to deal
* in the Software without restriction, including without limitation the rights
* to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
* copies of the Software, and to permit persons to whom the Software is
* furnished to do so, subject to the following conditions:
*
* The above copyright notice and this permission notice shall be included in
* all copies or substantial portions of the Software.
*
* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
* IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
* FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
* AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
* LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
* OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
* SOFTWARE.
*******************************************************************************
*
*/

#include <libwitch/wsh.h>
#include <termios.h>
#if defined(__sun) || defined(__sun__)
#define longjmp siglongjmp   /* Solaris: siglongjmp out of a handler to restore the signal mask */
#endif
#include <libwitch/wsh_functions.h>
#include <libwitch/wsh_help.h>
#include <libwitch/sigs.h>
#include <uthash.h>
#include <utlist.h>
#include <libgen.h>
#include <fenv.h>	/* FE_DFL_ENV / fesetenv -- restore masked FP env after fault recovery */
#include <lauxlib.h>
#ifdef __linux__
#include <sys/sendfile.h>
#endif
#include <string.h>
#include <regex.h>
#include <link.h>
#include <sys/syscall.h>
#if (defined(__x86_64__) || defined(__i386__)) && defined(__linux__)
#include <asm/prctl.h>
#endif
#include <dirent.h>
#include <limits.h>
#ifndef PATH_MAX
#define PATH_MAX 4096	/* GNU/Hurd defines no fixed PATH_MAX; cap wsh path buffers */
#endif
#ifdef __linux__
#include <linux/capability.h>
#endif

#ifndef ARCH_GET_FS
#define ARCH_GET_FS 0x1003
#endif
#ifndef ARCH_GET_GS
#define ARCH_GET_GS 0x1004
#endif

#define CARRAY_META "carray_meta"
#define CSTRUCT_META "cstruct_meta"
#define STRUCT_DEF_META "struct_def_meta"

/**
* Structures for lua2c() and struct2c()
* implementing binary reification
*/

typedef enum {
	CARRAY_CHARPTR,
	CARRAY_INT,
	CARRAY_LONG,
	CARRAY_VOIDPTR
} carray_type_t;

typedef struct {
	void *data;
	size_t length;
	carray_type_t type;
} carray_t;


// Structure field descriptor
typedef struct {
	char name[64];
	char type[32];
	size_t offset;
	size_t size;
} struct_field_t;

// Structure definition
typedef struct {
	char name[128];
	size_t total_size;
	size_t alignment;
	size_t field_count;
	struct_field_t *fields;
} struct_def_t;

// Structure instance (similar to carray_t)
typedef struct {
	void *data;
	struct_def_t *definition;
	int is_owned;		// Whether we own the memory
} cstruct_t;


/**
* Rust demangling function prototypes
*/
char* rust_demangle(const char* mangled);
void rust_demangle_free(char* ptr);

/**
* Imported function prototypes
*/
int userland_load_binary(char *fname);
int mk_lib(char *name, unsigned int noinit, unsigned int strip_vernum, unsigned int no_now_flag, unsigned int use_segments);
void init_multiarch_support(void);

/**
* Forward declarations
*/
int wsh_usage(char *name);
int wsh_print_version(void);
int add_symbol(char *symbol, char *libname, char *htype, char *hbind, unsigned long value, unsigned int size, unsigned long int addr);
static int carray_ptr(lua_State *L);
static void create_carray_metatable(lua_State *L);
static int carray_debug(lua_State *L);
void init_lua2c(lua_State *L);
static int print_array(lua_State *L);
static int cstruct_gc(lua_State * L);
static int cstruct_index(lua_State * L);
static int cstruct_newindex(lua_State * L);
static int cstruct_ptr(lua_State * L);
static int struct_def_gc(lua_State * L);
static int print_struct(lua_State * L);
static int load_struct_def(lua_State * L);
static int struct2c(lua_State * L);
static int ptr2struct(lua_State * L);
static int memory2c(lua_State * L);
static void create_cstruct_metatable(lua_State * L);
static void create_struct_def_metatable(lua_State * L);
void init_struct2c(lua_State * L);

// address sanitizer macro : disable a function by prepending ATTRIBUTE_NO_SANITIZE_ADDRESS to its definition
#if defined(__clang__) || defined (__GNUC__)
# define ATTRIBUTE_NO_SANITIZE_ADDRESS __attribute__((no_sanitize_address)) __attribute__((disable_sanitizer_instrumentation))
#else
# define ATTRIBUTE_NO_SANITIZE_ADDRESS
#endif

#if defined(__has_feature)
#   if __has_feature(address_sanitizer) // clang
#       define __SANITIZE_ADDRESS__ 	// GCC
#   endif
#endif

#if defined(__SANITIZE_ADDRESS__)
#define HAS_ASAN 1
#endif


#ifndef __amd64__
#if defined(__i386__)
/* i386: the instruction pointer is gregs[REG_EIP] (index 14). gregs[16] is
 * REG_EFL (flags), so the x86_64 value 16 yields a garbage PC on 32-bit. */
#  ifdef REG_EIP
#    define REG_RIP REG_EIP
#  else
#    define REG_RIP 14
#  endif
#else
#define REG_RIP    16
#endif
#endif

#if defined(__i386__) || defined(__amd64__)
#ifndef REG_EFL
#define REG_EFL 0
#endif
#ifndef REG_ERR
#define REG_ERR 0
#endif
#endif

/* GNU/System V symbol-type and symbol-versioning ELF constants: present in
 * glibc/FreeBSD <elf.h> but absent from OpenBSD <sys/exec_elf.h>. Define the
 * fixed gABI values when the system headers do not (no-ops elsewhere). */
#ifndef STT_GNU_IFUNC
#define STT_GNU_IFUNC 10
#endif
#ifndef STT_NUM
#define STT_NUM       7
#endif
#ifndef DT_VERSYM
#define DT_VERSYM     0x6ffffff0
#endif
#ifndef DT_VERDEF
#define DT_VERDEF     0x6ffffffc
#endif
#ifndef DT_VERDEFNUM
#define DT_VERDEFNUM  0x6ffffffd
#endif
#ifndef DT_VERNEED
#define DT_VERNEED    0x6ffffffe
#endif
#ifndef DT_VERNEEDNUM
#define DT_VERNEEDNUM 0x6fffffff
#endif

#ifdef __LP64__ // Generic 64b
#define Elf_Ehdr    Elf64_Ehdr
#define Elf_Shdr    Elf64_Shdr
#define Elf_Sym     Elf64_Sym
#define Elf_Addr    Elf64_Addr
#define Elf_Sword   Elf64_Sxword
#define Elf_Section Elf64_Half
#ifndef ELF_ST_BIND
#define ELF_ST_BIND ELF64_ST_BIND
#endif
#ifndef ELF_ST_TYPE
#define ELF_ST_TYPE ELF64_ST_TYPE
#endif
#define Elf_Rel     Elf64_Rel
#define Elf_Rela    Elf64_Rela
#define ELF_R_SYM   ELF64_R_SYM
#define ELF_R_TYPE  ELF64_R_TYPE
#define ELF_R_INFO  ELF64_R_INFO
#define Elf_Phdr    Elf64_Phdr
#define Elf_Xword   Elf64_Xword
#define Elf_Word    Elf64_Word
#define Elf_Off     Elf64_Off
#define ELFCLASS    ELFCLASS64
#define ELFMACHINE  EM_X86_64
#define CS_MODE     CS_MODE_64
#define RELOC_MODE  RELOC_X86_64
#define EXTRA_VDSO  "linux-vdso.so.1"
#else           // Generic 32b
#define Elf_Ehdr    Elf32_Ehdr
#define Elf_Shdr    Elf32_Shdr
#define Elf_Sym     Elf32_Sym
#define Elf_Addr    Elf32_Addr
#define Elf_Sword   Elf64_Sword
#define Elf_Section Elf32_Half
#ifndef ELF_ST_BIND
#define ELF_ST_BIND ELF32_ST_BIND
#endif
#ifndef ELF_ST_TYPE
#define ELF_ST_TYPE ELF32_ST_TYPE
#endif
#define Elf_Rel     Elf32_Rel
#define Elf_Rela    Elf32_Rela
#define ELF_R_SYM   ELF32_R_SYM
#define ELF_R_TYPE  ELF32_R_TYPE
#define ELF_R_INFO  ELF32_R_INFO
#define Elf_Phdr    Elf32_Phdr
#define Elf_Xword   Elf32_Xword
#define Elf_Word    Elf32_Word
#define Elf_Off     Elf32_Off
#define ELFCLASS    ELFCLASS32
#define ELFMACHINE  EM_386
#define CS_MODE     CS_MODE_32
#define RELOC_MODE  RELOC_X86_32
#if defined(__i386__)
#define EXTRA_VDSO  "linux-gate.so.1"	// i386 only
#else
#define EXTRA_VDSO  "linux-vdso.so.1"	// MIPS, ARM32, PPC32, ...
#endif
#endif

learn_t *protorecords = NULL;

/**
* Main wsh context
*/
extern wsh_t *wsh;

/**
* libcall() state shared with the signal handlers.
*
* wsh_in_call       : set only while the function under test runs (f() in
*                     libcall). Faults and timeouts are attributed to that
*                     function ONLY when this is set.
* wsh_in_post       : set while libcall() analyses the result (string probe,
*                     result table, storerun()). A fault here is a wsh bug, not
*                     a property of the function under test, and must not be
*                     recorded as its first signal / fault address / reason.
* wsh_internal_fault: an internal fault already happened in this libcall();
*                     a second one aborts instead of looping.
* wsh_jmp_ok        : wsh->longjmp_ptr points into a live libcall() frame. Once
*                     libcall() has returned that frame is gone, and jumping to
*                     it is undefined (glibc: "longjmp causes uninitialized
*                     stack frame", which aborts, faults again, and loops).
* wsh_jmp_high_ok   : same for wsh->longjmp_ptr_high (the shell loop).
* wsh_call_timeout  : per-call timeout in seconds (env WSH_TIMEOUT, default 3).
*                     Slow targets (e.g. 580MHz MIPS with FPU emulation) need
*                     much more than the x86-tuned default.
*/
static volatile sig_atomic_t wsh_in_call = 0;
static volatile sig_atomic_t wsh_in_post = 0;
static volatile sig_atomic_t wsh_internal_fault = 0;
static volatile sig_atomic_t wsh_jmp_ok = 0;
static volatile sig_atomic_t wsh_jmp_high_ok = 0;
static struct termios wsh_tty;
static volatile sig_atomic_t wsh_tty_saved = 0;
static unsigned int wsh_call_timeout = 3;

/* Portable fault-access classification
 *
 * Determine whether a SIGSEGV/SIGBUS was caused by a READ, WRITE, or
 * EXEC access.  Returns FAULT_READ / FAULT_WRITE / FAULT_EXEC /
 * FAULT_UNKNOWN using whichever hardware mechanism the architecture
 * provides.  Fully async-signal-safe.
 *
 * Architecture support:
 *   x86_64/i386   : page-fault error code  (gregs[REG_ERR])
 *   AArch64       : ESR from sigcontext __reserved[]
 *   ARM 32-bit    : DFSR from sigcontext error_code
 *   RISC-V        : instruction decode at faulting PC
 *   PowerPC       : DSISR + trap number
 *   MIPS          : instruction decode at faulting PC
 *   Other         : fault_addr == PC heuristic
 */

__attribute__((constructor))
static void _wsh_unbuffer_stdout(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);   /* adb shell pipe -> keep stdout unbuffered
	                                       so reflected printf()/TAG output appears in real order */
}

#if (defined(__FreeBSD__) || defined(__DragonFly__)) && (defined(__amd64__) || defined(__i386__))

/*
 * FreeBSD / DragonFly x86. The SA_SIGINFO handler receives a ucontext_t whose
 * uc_mcontext is the BSD mcontext_t -- named fields (mc_err/mc_rip), not glibc
 * gregs[]. DragonFly shares FreeBSD's amd64 mcontext layout and its sendsig()
 * bulk-copies the trapframe (tf_err -> mc_err), so the error code is present.
 * As on Linux x86 the CPU hands us the page-fault error code in mc_err
 * (bit 1 = write, bit 4 = instruction fetch), so no instruction decode is
 * needed; the faulting data address comes from si_addr (get_fault_addr).
 */
static inline unsigned int classify_fault(int signal, siginfo_t *s, ucontext_t *u)
{
	unsigned long err = (unsigned long)u->uc_mcontext.mc_err;
	(void)signal;

	if (err & (1UL << 4))
		return FAULT_EXEC;
	if (err & (1UL << 1))
		return FAULT_WRITE;
#if defined(__amd64__)
	if (s->si_addr == (void *)u->uc_mcontext.mc_rip)
#else
	if (s->si_addr == (void *)u->uc_mcontext.mc_eip)
#endif
		return FAULT_EXEC;
	return FAULT_READ;
}

static inline uintptr_t get_fault_pc(ucontext_t *u)
{
#if defined(__amd64__)
	return (uintptr_t)u->uc_mcontext.mc_rip;
#else
	return (uintptr_t)u->uc_mcontext.mc_eip;
#endif
}

#elif defined(__OpenBSD__) && (defined(__amd64__) || defined(__i386__))

/*
 * OpenBSD x86. Unlike Linux (gregs[REG_ERR]) and FreeBSD (mc_err), OpenBSD's
 * sendsig() does NOT copy the page-fault error code into the signal context
 * (sc_err / sc_trapno are left unset), so the x86 error-code shortcut is
 * unavailable here. We classify instead by decoding the faulting instruction
 * at sc_rip with capstone and reading the access type of the memory operand
 * that actually faulted -- the instruction-decode strategy wsh already uses on
 * non-x86 architectures. OpenBSD aliases ucontext_t to struct sigcontext (it
 * ships no <ucontext.h>), so sc_rip / GPRs are reached directly.
 */
#include <capstone/capstone.h>

static inline uintptr_t get_fault_pc(ucontext_t *u)
{
#if defined(__amd64__)
	return (uintptr_t)u->sc_rip;
#else
	return (uintptr_t)(uintptr_t)u->sc_eip;
#endif
}

/* Value of an x86 GPR (as named in capstone) from the OpenBSD sigcontext, used
 * to recompute a memory operand's effective address. */
static inline unsigned long obsd_regval(ucontext_t *u, x86_reg r)
{
	switch (r) {
#if defined(__amd64__)
	case X86_REG_RIP: return (unsigned long)u->sc_rip;
	case X86_REG_RAX: return (unsigned long)u->sc_rax;
	case X86_REG_RBX: return (unsigned long)u->sc_rbx;
	case X86_REG_RCX: return (unsigned long)u->sc_rcx;
	case X86_REG_RDX: return (unsigned long)u->sc_rdx;
	case X86_REG_RSI: return (unsigned long)u->sc_rsi;
	case X86_REG_RDI: return (unsigned long)u->sc_rdi;
	case X86_REG_RBP: return (unsigned long)u->sc_rbp;
	case X86_REG_RSP: return (unsigned long)u->sc_rsp;
	case X86_REG_R8:  return (unsigned long)u->sc_r8;
	case X86_REG_R9:  return (unsigned long)u->sc_r9;
	case X86_REG_R10: return (unsigned long)u->sc_r10;
	case X86_REG_R11: return (unsigned long)u->sc_r11;
	case X86_REG_R12: return (unsigned long)u->sc_r12;
	case X86_REG_R13: return (unsigned long)u->sc_r13;
	case X86_REG_R14: return (unsigned long)u->sc_r14;
	case X86_REG_R15: return (unsigned long)u->sc_r15;
#else
	case X86_REG_EIP: return (unsigned long)u->sc_eip;
	case X86_REG_EAX: return (unsigned long)u->sc_eax;
	case X86_REG_EBX: return (unsigned long)u->sc_ebx;
	case X86_REG_ECX: return (unsigned long)u->sc_ecx;
	case X86_REG_EDX: return (unsigned long)u->sc_edx;
	case X86_REG_ESI: return (unsigned long)u->sc_esi;
	case X86_REG_EDI: return (unsigned long)u->sc_edi;
	case X86_REG_EBP: return (unsigned long)u->sc_ebp;
	case X86_REG_ESP: return (unsigned long)u->sc_esp;
#endif
	default: return 0;
	}
}

static inline unsigned int classify_fault(int signal, siginfo_t *s, ucontext_t *u)
{
	/* capstone opened once, on the first fault -- which happens inside the
	 * tested libc function, never inside malloc -- so the single cs_open()
	 * allocation is safe in signal context; later faults reuse the handle via
	 * cs_disasm_iter(), which allocates nothing. */
	static csh handle = 0;
	static cs_insn *insn = NULL;
	uintptr_t pc = get_fault_pc(u);
	uintptr_t fault = (uintptr_t)s->si_addr;
	const uint8_t *code;
	size_t left = 15;
	uint64_t a = pc;
	unsigned int ret = FAULT_READ;
	int i, any_write = 0, any_read = 0;

	(void)signal;

	/* Instruction-fetch fault: the faulting address is the (unmapped) PC
	 * itself, so the opcode cannot be read there -- decide by si_addr == pc. */
	if (fault == pc)
		return FAULT_EXEC;

	if (!handle) {
#if defined(__amd64__)
		if (cs_open(CS_ARCH_X86, CS_MODE_64, &handle) != CS_ERR_OK)
			return FAULT_READ;
#else
		if (cs_open(CS_ARCH_X86, CS_MODE_32, &handle) != CS_ERR_OK)
			return FAULT_READ;
#endif
		cs_option(handle, CS_OPT_DETAIL, CS_OPT_ON);
		insn = cs_malloc(handle);
	}
	if (!insn)
		return FAULT_READ;

	code = (const uint8_t *)pc;
	if (cs_disasm_iter(handle, &code, &left, &a, insn) && insn->detail) {
		cs_x86 *x = &insn->detail->x86;
		for (i = 0; i < x->op_count; i++) {
			cs_x86_op *op = &x->operands[i];
			unsigned long ea;
			if (op->type != X86_OP_MEM)
				continue;
			if (op->access & CS_AC_WRITE) any_write = 1;
			if (op->access & CS_AC_READ)  any_read  = 1;
			ea  = obsd_regval(u, op->mem.base);
			if (op->mem.index != X86_REG_INVALID)
				ea += obsd_regval(u, op->mem.index) * (unsigned long)op->mem.scale;
			ea += (unsigned long)op->mem.disp;
			/* The operand whose effective address lands on the faulting page
			 * is the one that faulted -- its access type is the answer. This
			 * disambiguates two-memory-operand ops (e.g. rep movs: src read +
			 * dst write). */
			if ((ea & ~0xfffUL) == (fault & ~0xfffUL))
				return (op->access & CS_AC_WRITE) ? FAULT_WRITE : FAULT_READ;
		}
		/* No operand EA matched (unusual): fall back to the operands' access
		 * bits -- a store instruction is a write, otherwise a read. */
		if (any_write) ret = FAULT_WRITE;
		else if (any_read) ret = FAULT_READ;
	}
	return ret;
}

#elif defined(__GNU__) && (defined(__i386__) || defined(__amd64__))

/*
 * GNU/Hurd x86. GNU Mach delivers EXC_BAD_ACCESS without the x86 page-fault
 * error code, so uc_mcontext.gregs[REG_ERR] carries no read/write bit (it reads
 * 0, and every access would look like a read). We classify instead by decoding
 * the faulting instruction with capstone -- the same strategy as the OpenBSD
 * x86 branch above -- reaching the registers through glibc's gregs[] array,
 * which Hurd DOES populate with the GPRs and the PC. capstone is built by the
 * installer on Hurd (no system capstone there).
 */
#include <capstone/capstone.h>

static inline uintptr_t get_fault_pc(ucontext_t *u)
{
#if defined(__amd64__)
	return (uintptr_t)u->uc_mcontext.gregs[REG_RIP];
#else
	return (uintptr_t)u->uc_mcontext.gregs[REG_EIP];
#endif
}

/* capstone x86_reg -> value from Hurd's gregs[], to recompute a memory
 * operand's effective address. */
static inline unsigned long hurd_regval(ucontext_t *u, x86_reg r)
{
	switch (r) {
#if defined(__amd64__)
	case X86_REG_RIP: return (unsigned long)u->uc_mcontext.gregs[REG_RIP];
	case X86_REG_RAX: return (unsigned long)u->uc_mcontext.gregs[REG_RAX];
	case X86_REG_RBX: return (unsigned long)u->uc_mcontext.gregs[REG_RBX];
	case X86_REG_RCX: return (unsigned long)u->uc_mcontext.gregs[REG_RCX];
	case X86_REG_RDX: return (unsigned long)u->uc_mcontext.gregs[REG_RDX];
	case X86_REG_RSI: return (unsigned long)u->uc_mcontext.gregs[REG_RSI];
	case X86_REG_RDI: return (unsigned long)u->uc_mcontext.gregs[REG_RDI];
	case X86_REG_RBP: return (unsigned long)u->uc_mcontext.gregs[REG_RBP];
	case X86_REG_RSP: return (unsigned long)u->uc_mcontext.gregs[REG_RSP];
	case X86_REG_R8:  return (unsigned long)u->uc_mcontext.gregs[REG_R8];
	case X86_REG_R9:  return (unsigned long)u->uc_mcontext.gregs[REG_R9];
	case X86_REG_R10: return (unsigned long)u->uc_mcontext.gregs[REG_R10];
	case X86_REG_R11: return (unsigned long)u->uc_mcontext.gregs[REG_R11];
	case X86_REG_R12: return (unsigned long)u->uc_mcontext.gregs[REG_R12];
	case X86_REG_R13: return (unsigned long)u->uc_mcontext.gregs[REG_R13];
	case X86_REG_R14: return (unsigned long)u->uc_mcontext.gregs[REG_R14];
	case X86_REG_R15: return (unsigned long)u->uc_mcontext.gregs[REG_R15];
#else
	case X86_REG_EIP: return (unsigned long)u->uc_mcontext.gregs[REG_EIP];
	case X86_REG_EAX: return (unsigned long)u->uc_mcontext.gregs[REG_EAX];
	case X86_REG_EBX: return (unsigned long)u->uc_mcontext.gregs[REG_EBX];
	case X86_REG_ECX: return (unsigned long)u->uc_mcontext.gregs[REG_ECX];
	case X86_REG_EDX: return (unsigned long)u->uc_mcontext.gregs[REG_EDX];
	case X86_REG_ESI: return (unsigned long)u->uc_mcontext.gregs[REG_ESI];
	case X86_REG_EDI: return (unsigned long)u->uc_mcontext.gregs[REG_EDI];
	case X86_REG_EBP: return (unsigned long)u->uc_mcontext.gregs[REG_EBP];
	case X86_REG_ESP: return (unsigned long)u->uc_mcontext.gregs[REG_ESP];
#endif
	default: return 0;
	}
}

static inline unsigned int classify_fault(int signal, siginfo_t *s, ucontext_t *u)
{
	static csh handle = 0;
	static cs_insn *insn = NULL;
	uintptr_t pc = get_fault_pc(u);
	uintptr_t fault = (uintptr_t)s->si_addr;
	const uint8_t *code;
	size_t left = 15;
	uint64_t a = pc;
	unsigned int ret = FAULT_READ;
	int i, any_write = 0, any_read = 0;

	(void)signal;

	/* Instruction-fetch fault: faulting address is the (unmapped) PC itself. */
	if (fault == pc)
		return FAULT_EXEC;

	if (!handle) {
#if defined(__amd64__)
		if (cs_open(CS_ARCH_X86, CS_MODE_64, &handle) != CS_ERR_OK)
			return FAULT_READ;
#else
		if (cs_open(CS_ARCH_X86, CS_MODE_32, &handle) != CS_ERR_OK)
			return FAULT_READ;
#endif
		cs_option(handle, CS_OPT_DETAIL, CS_OPT_ON);
		insn = cs_malloc(handle);
	}
	if (!insn)
		return FAULT_READ;

	code = (const uint8_t *)pc;
	if (cs_disasm_iter(handle, &code, &left, &a, insn) && insn->detail) {
		cs_x86 *x = &insn->detail->x86;
		for (i = 0; i < x->op_count; i++) {
			cs_x86_op *op = &x->operands[i];
			unsigned long ea;
			if (op->type != X86_OP_MEM)
				continue;
			if (op->access & CS_AC_WRITE) any_write = 1;
			if (op->access & CS_AC_READ)  any_read  = 1;
			ea  = hurd_regval(u, op->mem.base);
			if (op->mem.index != X86_REG_INVALID)
				ea += hurd_regval(u, op->mem.index) * (unsigned long)op->mem.scale;
			ea += (unsigned long)op->mem.disp;
			/* The operand whose effective address lands on the faulting page is
			 * the one that faulted -- disambiguates two-memory-operand ops. */
			if ((ea & ~0xfffUL) == (fault & ~0xfffUL)) {
				/* Trust capstone's per-operand access bits when it sets them
				 * (i386 rep movs/stos, amd64 ERMS). */
				if (op->access & (CS_AC_READ | CS_AC_WRITE))
					return (op->access & CS_AC_WRITE) ? FAULT_WRITE : FAULT_READ;
				/* capstone leaves access == 0 on the AVX/EVEX vector-store forms
				 * glibc's amd64 memcpy/memset/strncpy pick for large counts. In
				 * x86 two-operand encodings operand 0 is the destination, so a
				 * faulting memory operand at index 0 is a write, a later one a
				 * read. */
				return (i == 0) ? FAULT_WRITE : FAULT_READ;
			}
		}
		if (any_write) ret = FAULT_WRITE;
		else if (any_read) ret = FAULT_READ;
	}
	return ret;
}

#elif defined(__i386__) || defined(__amd64__)

static inline unsigned int classify_fault(int signal, siginfo_t *s, ucontext_t *u)
{
	unsigned long err = (unsigned long)u->uc_mcontext.gregs[REG_ERR];

	/* Bit 4: instruction fetch (requires NX/XD) */
	if (err & (1UL << 4))
		return FAULT_EXEC;
	/* Bit 1: write access */
	if (err & (1UL << 1))
		return FAULT_WRITE;
	/* On old CPUs without NX, exec faults look like reads.
	 * Check if fault address matches the instruction pointer. */
	if (s->si_addr == (void *)u->uc_mcontext.gregs[REG_RIP])
		return FAULT_EXEC;
	return FAULT_READ;
}

static inline uintptr_t get_fault_pc(ucontext_t *u)
{
	return (uintptr_t)u->uc_mcontext.gregs[REG_RIP];
}

#elif defined(__aarch64__) && (defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__))

/*
 * BSD/arm64: no ESR in the signal frame, so classify by decoding the
 * faulting instruction -- but WITHOUT capstone. capstone's decoder runs
 * inside the SIGSEGV handler, and capstone 4.0's AArch64_getInstruction
 * segfaults there on OpenBSD (and calling a disassembler library from a
 * signal handler is fragile across capstone versions anyway). AArch64 is
 * fixed-width 32-bit and every load/store encoding carries the
 * load(1)/store(0) distinction in bit 22 (LDR/STR, LDP/STP, LDRB/STRB,
 * LDUR/STUR, exclusive and SIMD forms all agree), so a single read of the
 * faulting instruction word is enough: malloc-free, signal-safe, and
 * capstone-version-independent. PC: FreeBSD mc_gpregs.gp_elr, OpenBSD
 * sc_elr (ucontext_t aliases struct sigcontext).
 */
static inline uintptr_t get_fault_pc(ucontext_t *u)
{
#if defined(__OpenBSD__)
	return (uintptr_t)u->sc_elr;   /* OpenBSD: ucontext_t aliases struct sigcontext */
#elif defined(__NetBSD__)
	return (uintptr_t)_UC_MACHINE_PC(u);   /* NetBSD: uc_mcontext.__gregs[_REG_PC] */
#elif defined(__CHERI__)
	/* CheriBSD (Morello): GPRs live in mc_capregs; the ELR is the capability
	 * cap_elr (__uintcap_t). Kept as uintptr_t so a pure-capability build
	 * preserves the valid code capability for the instruction read in
	 * classify_fault(); a hybrid build sees a plain 64-bit address. */
	return (uintptr_t)u->uc_mcontext.mc_capregs.cap_elr;   /* CheriBSD */
#else
	return (uintptr_t)u->uc_mcontext.mc_gpregs.gp_elr;   /* FreeBSD */
#endif
}

static inline unsigned int classify_fault(int signal, siginfo_t *s, ucontext_t *u)
{
	uintptr_t pc = get_fault_pc(u);

	(void)signal;

	/* Instruction-fetch fault: the faulting address equals the PC. */
	if (s->si_addr == (void *)pc)
		return FAULT_EXEC;

#if defined(__OpenBSD__)
	/*
	 * OpenBSD/arm64 maps .text execute-only, so the faulting instruction
	 * cannot be decoded in-process -- but it does not need to be: OpenBSD
	 * delivers ESR_EL1 to userland in si_trapno (initsiginfo: si_trapno =
	 * trapno; arm64 udata_abort passes the ESR as trapno). si_trapno is int,
	 * but the exception class (bits 31:26) and the data-abort WnR bit (bit 6)
	 * are in the low 32 bits, so the truncation is lossless here. No *pc read
	 * -> no re-entrant fault. EC 0x24/0x25 = data abort (WnR = write, unless
	 * CM bit 8 = cache maintenance); EC 0x20/0x21 = instruction abort.
	 */
	{
		uint32_t esr = (uint32_t) s->si_trapno;
		unsigned int ec = (esr >> 26) & 0x3f;
		if (ec == 0x20 || ec == 0x21)
			return FAULT_EXEC;
		if (ec == 0x24 || ec == 0x25)
			return (!(esr & (1u << 8)) && (esr & (1u << 6)))
			       ? FAULT_WRITE : FAULT_READ;
		return FAULT_UNKNOWN;
	}
#else
	{
		/* FreeBSD/arm64: .text is readable; decode the faulting insn.
		 * AArch64 is fixed-width 32-bit and bit 22 is load(1)/store(0)
		 * across LDR/STR, LDP/STP, LDRB/STRB, LDUR/STUR, exclusive and
		 * SIMD forms. No library call and no allocation -- signal-safe. */
		uint32_t insn = *(const volatile uint32_t *)pc;
		if ((insn & 0x0a000000u) == 0x08000000u)
			return (insn & (1u << 22)) ? FAULT_READ : FAULT_WRITE;
		return FAULT_UNKNOWN;
	}
#endif
}

#elif defined(__aarch64__)

#ifndef ESR_MAGIC
#define ESR_MAGIC 0x45535201
#endif

/*
 * Walk sigcontext.__reserved[] to find the ESR_MAGIC block.
 * The kernel stores ESR_EL1 there on SIGSEGV/SIGBUS.
 */
static inline uint64_t get_esr_from_reserved(void *reserved, size_t reserved_size)
{
	size_t offset = 0;
	while (offset + sizeof(struct _aarch64_ctx) <= reserved_size) {
		struct _aarch64_ctx *hdr = (struct _aarch64_ctx *)((char *)reserved + offset);
		if (hdr->magic == 0 && hdr->size == 0)
			break;
		if (hdr->magic == ESR_MAGIC) {
			struct esr_context *esr_ctx = (struct esr_context *)hdr;
			return esr_ctx->esr;
		}
		if (hdr->size == 0)
			break;
		offset += hdr->size;
	}
	return 0;
}

static inline unsigned int classify_fault(int signal, siginfo_t *s, ucontext_t *u)
{
	uint64_t esr = get_esr_from_reserved(
		(void *)u->uc_mcontext.__reserved,
		sizeof(u->uc_mcontext.__reserved));

	if (esr) {
		unsigned int ec = (esr >> 26) & 0x3F;

		/* EC 0x20/0x21 = Instruction Abort (from EL0 / EL1) */
		if (ec == 0x20 || ec == 0x21)
			return FAULT_EXEC;

		/* EC 0x24/0x25 = Data Abort — bit 6 (WnR) = write */
		if (ec == 0x24 || ec == 0x25)
			return (esr & (1ULL << 6)) ? FAULT_WRITE : FAULT_READ;
	}

	/* Fallback: si_addr == PC suggests exec */
	if (s->si_addr == (void *)u->uc_mcontext.pc)
		return FAULT_EXEC;

	return FAULT_UNKNOWN;
}

static inline uintptr_t get_fault_pc(ucontext_t *u)
{
	return (uintptr_t)u->uc_mcontext.pc;
}

#elif defined(__arm__)

static inline unsigned int classify_fault(int signal, siginfo_t *s, ucontext_t *u)
{
	/*
	 * ARM 32-bit: the kernel passes the DFSR (Data Fault Status Register)
	 * in sigcontext.error_code.  Bit 11 = WnR (Write not Read).
	 * Prefetch aborts have fault_addr == PC.
	 */
	if (s->si_addr == (void *)u->uc_mcontext.arm_pc)
		return FAULT_EXEC;
	if (u->uc_mcontext.error_code & (1U << 11))
		return FAULT_WRITE;
	return FAULT_READ;
}

static inline uintptr_t get_fault_pc(ucontext_t *u)
{
	return (uintptr_t)u->uc_mcontext.arm_pc;
}

#elif defined(__riscv)

/*
 * RISC-V does not expose scause to userspace signal handlers.
 * Classify by decoding the faulting instruction at the PC.
 */
static inline unsigned int riscv_classify_insn(uintptr_t pc)
{
	uint16_t lo;

	/* Read the first 2 bytes at PC.  If the low 2 bits are both
	 * set, it is a 32-bit instruction; otherwise 16-bit compressed. */
	lo = *(const volatile uint16_t *)pc;

	if ((lo & 0x3) == 0x3) {
		/* 32-bit instruction — opcode in bits [6:0] */
		uint32_t insn = *(const volatile uint32_t *)pc;
		uint8_t opcode = insn & 0x7F;
		switch (opcode) {
		case 0x03:                /* LOAD      */
		case 0x07:                /* LOAD-FP   */
			return FAULT_READ;
		case 0x23:                /* STORE     */
		case 0x27:                /* STORE-FP  */
			return FAULT_WRITE;
		case 0x2F:                /* AMO (atomic read-modify-write) */
			return FAULT_WRITE;   /* conservatively: write */
		}
	} else {
		/* 16-bit compressed (RVC) — opcode in bits [1:0] + funct3 [15:13] */
		uint8_t op  = lo & 0x3;
		uint8_t f3  = (lo >> 13) & 0x7;
		if (op == 0x0) {
			/* C.LW, C.FLW, C.LD, C.FLD, C.LQ */
			if (f3 == 0x2 || f3 == 0x3 || f3 == 0x1 || f3 == 0x6)
				return FAULT_READ;
			/* C.SW, C.FSW, C.SD, C.FSD, C.SQ */
			if (f3 == 0x5 || f3 == 0x7 || f3 == 0x4)
				return FAULT_WRITE;
		} else if (op == 0x2) {
			/* C.LWSP, C.FLWSP, C.LDSP, C.FLDSP */
			if (f3 == 0x2 || f3 == 0x3 || f3 == 0x1)
				return FAULT_READ;
			/* C.SWSP, C.FSWSP, C.SDSP, C.FSDSP */
			if (f3 == 0x5 || f3 == 0x6 || f3 == 0x7)
				return FAULT_WRITE;
		}
	}

	return FAULT_UNKNOWN;
}

static inline unsigned int classify_fault(int signal, siginfo_t *s, ucontext_t *u)
{
	uintptr_t pc = (uintptr_t)u->uc_mcontext.__gregs[REG_PC];

	/* Exec fault: si_addr == PC */
	if (s->si_addr == (void *)pc)
		return FAULT_EXEC;

	/* Decode the faulting instruction */
	return riscv_classify_insn(pc);
}

static inline uintptr_t get_fault_pc(ucontext_t *u)
{
	return (uintptr_t)u->uc_mcontext.__gregs[REG_PC];
}

#elif (defined(__powerpc__) || defined(__powerpc64__) || defined(__ppc__)) && defined(__FreeBSD__)

/*
 * FreeBSD PowerPC. The SA_SIGINFO handler receives a ucontext_t whose
 * uc_mcontext is a flat mcontext_t (no Linux pt_regs). The trapframe is
 * exposed through mc_frame[] macros (<machine/ucontext.h>): mc_srr0 is the
 * faulting instruction address, mc_exc the exception vector (0x300 = DSI
 * data access, 0x400 = ISI instruction fetch), mc_dsisr the DSISR and
 * mc_dar the faulting data address. As on Linux PPC the CPU hands us the
 * access type in DSISR (IBM bit 6, i.e. C (1<<25), set on a store), so no
 * instruction decode is needed; the faulting data address comes from
 * si_addr (get_fault_addr). Little- and big-endian PPC share this layout.
 */
static inline unsigned int classify_fault(int signal, siginfo_t *s, ucontext_t *u)
{
	unsigned long exc = (unsigned long)u->uc_mcontext.mc_exc;
	(void)signal;

	if (exc == 0x400)
		return FAULT_EXEC;		/* ISI: instruction fetch */
	if (exc == 0x300) {			/* DSI: data access */
		if ((unsigned long)u->uc_mcontext.mc_dsisr & (1UL << 25))
			return FAULT_WRITE;	/* DSISR store bit (IBM bit 6) */
		return FAULT_READ;
	}
	if (s->si_addr == (void *)u->uc_mcontext.mc_srr0)
		return FAULT_EXEC;
	return FAULT_UNKNOWN;
}

static inline uintptr_t get_fault_pc(ucontext_t *u)
{
	return (uintptr_t)u->uc_mcontext.mc_srr0;
}

#elif defined(__powerpc__) || defined(__powerpc64__) || defined(__ppc__)

/*
 * musl leaves `struct pt_regs` opaque in userspace, so its fields cannot be
 * named -- but the mcontext still hands us the pointer, and the powerpc
 * pt_regs layout is a fixed kernel ABI (an array of unsigned longs: NIP at
 * slot 32, TRAP at 40, DSISR at 42). Index those slots on musl; glibc
 * completes the struct, keeps the named fields, and its codegen is unchanged.
 */
#if defined(__linux__) && !defined(__GLIBC__)
#  define WSH_PPC_NIP(r)   (((unsigned long *)(r))[32])  /* PT_NIP   */
#  define WSH_PPC_TRAP(r)  (((unsigned long *)(r))[40])  /* PT_TRAP  */
#  define WSH_PPC_DSISR(r) (((unsigned long *)(r))[42])  /* PT_DSISR */
#else
#  define WSH_PPC_NIP(r)   ((r)->nip)
#  define WSH_PPC_TRAP(r)  ((r)->trap)
#  define WSH_PPC_DSISR(r) ((r)->dsisr)
#endif

static inline unsigned int classify_fault(int signal, siginfo_t *s, ucontext_t *u)
{
	/*
	 * PPC: the kernel passes pt_regs in the mcontext.
	 *   trap = 0x400 (ISI) -> instruction fetch
	 *   trap = 0x300 (DSI) -> data access; DSISR bit 25 = store
	 */
	struct pt_regs *regs = u->uc_mcontext.regs;
	unsigned long trap = WSH_PPC_TRAP(regs);

	if (trap == 0x400)
		return FAULT_EXEC;
	if (trap == 0x300) {
		if (WSH_PPC_DSISR(regs) & (1UL << 25))
			return FAULT_WRITE;
		return FAULT_READ;
	}

	/* Fallback for other trap types */
	if (s->si_addr == (void *)WSH_PPC_NIP(regs))
		return FAULT_EXEC;
	return FAULT_UNKNOWN;
}

static inline uintptr_t get_fault_pc(ucontext_t *u)
{
	return (uintptr_t)WSH_PPC_NIP(u->uc_mcontext.regs);
}

#elif defined(__mips__) || defined(__mips64__)

/*
 * MIPS does not expose the Cause register to userspace.
 * Decode the faulting instruction at PC.
 */

/* Access type of one MIPS32/MIPS64 (pre-R6) instruction word. */
static inline unsigned int mips_classify_opcode(uint32_t insn)
{
	switch ((insn >> 26) & 0x3F) {
	/* Loads */
	case 0x20: /* LB   */ case 0x21: /* LH   */ case 0x22: /* LWL  */
	case 0x23: /* LW   */ case 0x24: /* LBU  */ case 0x25: /* LHU  */
	case 0x26: /* LWR  */ case 0x27: /* LWU  */ case 0x30: /* LL   */
	case 0x31: /* LWC1 */ case 0x32: /* LWC2 */ case 0x34: /* LLD  */
	case 0x35: /* LDC1 */ case 0x36: /* LDC2 */ case 0x37: /* LD   */
	case 0x1A: /* LDL  */ case 0x1B: /* LDR  */
		return FAULT_READ;
	/* Stores (SC/SCD read-modify-write: classified as write) */
	case 0x28: /* SB   */ case 0x29: /* SH   */ case 0x2A: /* SWL  */
	case 0x2B: /* SW   */ case 0x2C: /* SDL  */ case 0x2D: /* SDR  */
	case 0x2E: /* SWR  */ case 0x38: /* SC   */ case 0x39: /* SWC1 */
	case 0x3A: /* SWC2 */ case 0x3C: /* SCD  */ case 0x3D: /* SDC1 */
	case 0x3E: /* SDC2 */ case 0x3F: /* SD   */
		return FAULT_WRITE;
	/* COP1X: indexed FP loads/stores (MIPS32r2 / MIPS64) */
	case 0x13:
		switch (insn & 0x3F) {
		case 0x00: /* LWXC1 */ case 0x01: /* LDXC1 */ case 0x05: /* LUXC1 */
			return FAULT_READ;
		case 0x08: /* SWXC1 */ case 0x09: /* SDXC1 */ case 0x0D: /* SUXC1 */
			return FAULT_WRITE;
		}
		break;
	}
	return FAULT_UNKNOWN;
}

/* Is this a branch/jump, i.e. followed by a delay slot? */
static inline int mips_is_branch(uint32_t insn)
{
	switch ((insn >> 26) & 0x3F) {
	case 0x00:	/* SPECIAL: JR, JALR (and .HB variants) */
		return ((insn & 0x3F) == 0x08) || ((insn & 0x3F) == 0x09);
	case 0x01:	/* REGIMM: BLTZ, BGEZ, BLTZAL, BGEZAL (+ likely) */
	case 0x02:	/* J    */ case 0x03:	/* JAL  */
	case 0x04:	/* BEQ  */ case 0x05:	/* BNE  */
	case 0x06:	/* BLEZ */ case 0x07:	/* BGTZ */
	case 0x14:	/* BEQL */ case 0x15:	/* BNEL */
	case 0x16:	/* BLEZL*/ case 0x17:	/* BGTZL*/
	case 0x1D:	/* JALX */
		return 1;
	case 0x11:	/* COP1: BC1F/BC1T(L) */
	case 0x12:	/* COP2: BC2F/BC2T(L) */
		return ((insn >> 21) & 0x1F) == 0x08;
	}
	return 0;
}

static inline unsigned int mips_classify_insn(uintptr_t pc)
{
	uint32_t insn = *(const volatile uint32_t *)pc;
	unsigned int f = mips_classify_opcode(insn);

	/*
	* Fault in a branch delay slot: the kernel reports the BRANCH as the
	* faulting PC (EPC with Cause.BD set; Cause is not visible to userspace),
	* and the access that faulted is the next instruction. Optimized MIPS
	* string/memory routines put loads in delay slots all the time, so
	* without this they classified as FAULT_UNKNOWN and were never learned.
	*/
	if ((f == FAULT_UNKNOWN) && mips_is_branch(insn)) {
		f = mips_classify_opcode(*(const volatile uint32_t *)(pc + 4));
	}
	return f;
}

static inline unsigned int classify_fault(int signal, siginfo_t *s, ucontext_t *u)
{
#if defined(__OpenBSD__)
	uintptr_t pc = (uintptr_t)u->sc_pc;   /* OpenBSD: ucontext_t aliases struct sigcontext */
#else
	uintptr_t pc = (uintptr_t)u->uc_mcontext.pc;
#endif

	if (s->si_addr == (void *)pc)
		return FAULT_EXEC;

#if defined(__OpenBSD__)
	/*
	 * OpenBSD/mips64 delivers the faulting access type to userland in
	 * si_trapno: itsa() sets ucode = access_type (PROT_READ on a TLB load
	 * miss, PROT_WRITE on a store miss, PROT_EXEC on an instruction fetch)
	 * and passes it as the trapsignal() trapno, stored into si_trapno by
	 * initsiginfo(). So no instruction decode (and no execute-only .text
	 * read) is needed -- just read the vm_prot_t mask.
	 */
	(void)pc;
	{
		int at = s->si_trapno;		/* vm_prot_t: PROT_READ 1, WRITE 2, EXEC 4 */
		if (at & PROT_EXEC)  return FAULT_EXEC;
		if (at & PROT_WRITE) return FAULT_WRITE;
		if (at & PROT_READ)  return FAULT_READ;
		return FAULT_UNKNOWN;
	}
#else
	return mips_classify_insn(pc);
#endif
}

static inline uintptr_t get_fault_pc(ucontext_t *u)
{
#if defined(__OpenBSD__)
	return (uintptr_t)u->sc_pc;
#else
	return (uintptr_t)u->uc_mcontext.pc;
#endif
}

#elif defined(__s390x__) || defined(__s390__)

/*
 * s390 / z/Architecture.
 *
 * The hardware produces a translation-exception identification (TEID) that
 * encodes the access type, but the kernel consumes it and does NOT mirror it
 * into the userspace sigcontext. So, exactly as on RISC-V and MIPS, we classify
 * by decoding the faulting instruction. The faulting instruction address is the
 * PSW address (uc_mcontext.psw.addr); the GPRs are uc_mcontext.gregs[0..15]; and
 * s->si_addr carries the faulting DATA address, which lets us tell apart the two
 * storage operands of the SS-format instructions (MVC/NC/OC/XC/TR/...).
 *
 * Caveat on PSW position: region/segment/page-translation exceptions are
 * NULLIFYING, so the PSW points AT the faulting instruction -- this covers every
 * fault wsh provokes (an unmapped pointer -> SEGV_MAPERR, and the PROT_NONE
 * globals tracer), so decode-at-PC is correct for them. A true protection
 * exception (write to a mapped read-only page) is SUPPRESSING: the PSW points
 * PAST the instruction and the instruction-length code needed to back up is not
 * exported to userspace. We therefore return FAULT_UNKNOWN rather than guess
 * when the byte at the PSW is not a recognised storage access.
 *
 * Instruction length is in the top two bits of the first opcode byte
 * (00b->2, 01b/10b->4, 11b->6 bytes); only needed for SS operand decode here.
 *
 * NB: field names (psw.addr, gregs[]) are the glibc/kernel _sigregs layout,
 * which is also what musl mirrors on s390x.
 */

/* Effective address of a D(X,B) / D(B) operand. GPR0 as base or index means
 * "no register" (contributes 0), per the architecture. */
static inline unsigned long s390_ea(ucontext_t *u, unsigned int b,
				    unsigned int x, long disp)
{
	unsigned long a = (unsigned long)disp;
	if (b) { a += (unsigned long)u->uc_mcontext.gregs[b]; }
	if (x) { a += (unsigned long)u->uc_mcontext.gregs[x]; }
	return a;
}

/* RXY-a/b (0xE3...): extended opcode in byte 6. Common subset; unknown->UNKNOWN. */
static inline unsigned int s390_e3(unsigned char xop)
{
	switch (xop) {
	/* loads and memory-reading arithmetic/compare */
	case 0x02: /* LTG  */ case 0x04: /* LG   */ case 0x08: /* AG   */
	case 0x09: /* SG   */ case 0x0A: /* ALG  */ case 0x0B: /* SLG  */
	case 0x0C: /* MSG  */ case 0x0F: /* LRVG */ case 0x12: /* LT   */
	case 0x14: /* LGF  */ case 0x16: /* LLGF */ case 0x17: /* LLGT */
	case 0x18: /* AGF  */ case 0x1C: /* MSGF */ case 0x1E: /* LRV  */
	case 0x20: /* CG   */ case 0x21: /* CLG  */ case 0x30: /* CGF  */
	case 0x31: /* CLGF */ case 0x54: /* NY   */ case 0x55: /* CLY  */
	case 0x56: /* OY   */ case 0x57: /* XY   */ case 0x58: /* LY   */
	case 0x59: /* CY   */ case 0x5A: /* AY   */ case 0x5B: /* SY   */
	case 0x5E: /* ALY  */ case 0x5F: /* SLY  */ case 0x64: /* LEY  */
	case 0x65: /* LDY  */ case 0x76: /* LB   */ case 0x90: /* LLGC */
	case 0x91: /* LLGH */ case 0x94: /* LLC  */ case 0x95: /* LLH  */
		return FAULT_READ;
	/* stores */
	case 0x24: /* STG  */ case 0x2F: /* STRVG*/ case 0x3E: /* STRV */
	case 0x50: /* STY  */ case 0x66: /* STEY */ case 0x67: /* STDY */
	case 0x70: /* STHY */ case 0x72: /* STCY */
		return FAULT_WRITE;
	}
	return FAULT_UNKNOWN;
}

/* RSY (0xEB...): extended opcode in byte 6. Atomic load-and-op and CS are
 * read-modify-write and reported as WRITE. */
static inline unsigned int s390_eb(unsigned char xop)
{
	switch (xop) {
	case 0x04: /* LMG  */
		return FAULT_READ;
	case 0x24: /* STMG */ case 0x30: /* CSG  */ case 0x3E: /* CDSG */
	case 0xF4: /* LAN  */ case 0xF6: /* LAO  */ case 0xF7: /* LAX  */
	case 0xF8: /* LAA  */ case 0xFA: /* LAAL */
		return FAULT_WRITE;
	}
	return FAULT_UNKNOWN;
}

/* Vector (0xE7...): extended opcode in byte 6. Modern glibc memcpy/memset/
 * strlen on z13+ are vectorised, so these matter for fuzzing libc. */
static inline unsigned int s390_e7(unsigned char xop)
{
	switch (xop) {
	case 0x00: /* VLEB  */ case 0x01: /* VLEH  */ case 0x02: /* VLEG  */
	case 0x03: /* VLEF  */ case 0x04: /* VLLEZ */ case 0x05: /* VLREP */
	case 0x06: /* VL    */ case 0x07: /* VLBB  */ case 0x36: /* VLM   */
	case 0x37: /* VLL   */
		return FAULT_READ;
	case 0x08: /* VSTEB */ case 0x09: /* VSTEH */ case 0x0A: /* VSTEG */
	case 0x0B: /* VSTEF */ case 0x0E: /* VST   */ case 0x3E: /* VSTM  */
	case 0x3F: /* VSTL  */
		return FAULT_WRITE;
	}
	return FAULT_UNKNOWN;
}

static inline unsigned int s390_classify_insn(ucontext_t *u, siginfo_t *s,
					      unsigned long iaddr, unsigned long fa,
					      int depth, unsigned long *ea)
{
	const volatile unsigned char *ip = (const volatile unsigned char *)iaddr;
	unsigned char op = ip[0];

	switch (op) {
	/* ---- RX (4-byte) loads / reading arithmetic: storage operand D2(X2,B2),
	 * 12-bit displacement -> byte-precise effective address ---- */
	case 0x58: /* L   */ case 0x48: /* LH  */ case 0x43: /* IC  */
	case 0x68: /* LD  */ case 0x78: /* LE  */ case 0x59: /* C   */
	case 0x49: /* CH  */ case 0x55: /* CL  */ case 0x5A: /* A   */
	case 0x4A: /* AH  */ case 0x5E: /* AL  */ case 0x5B: /* S   */
	case 0x4B: /* SH  */ case 0x5F: /* SL  */ case 0x54: /* N   */
	case 0x56: /* O   */ case 0x57: /* X   */ case 0x5C: /* M   */
	case 0x4C: /* MH  */ case 0x5D: /* D   */ case 0x71: /* MS  */
		if (ea) { *ea = s390_ea(u, ip[2] >> 4, ip[1] & 0x0f,
					(long)(((ip[2] & 0x0f) << 8) | ip[3])); }
		return FAULT_READ;
	/* ---- RX stores ---- */
	case 0x50: /* ST  */ case 0x40: /* STH */ case 0x42: /* STC */
	case 0x60: /* STD */ case 0x70: /* STE */
		if (ea) { *ea = s390_ea(u, ip[2] >> 4, ip[1] & 0x0f,
					(long)(((ip[2] & 0x0f) << 8) | ip[3])); }
		return FAULT_WRITE;

	/* ---- RS / SI: base+displacement, no index (B at byte-2 high nibble) ---- */
	case 0x98: /* LM   */ case 0xBF: /* ICM  */ case 0xBB: /* CDS (read side) */
	case 0x91: /* TM   */ case 0x95: /* CLI  */
		if (ea) { *ea = s390_ea(u, ip[2] >> 4, 0,
					(long)(((ip[2] & 0x0f) << 8) | ip[3])); }
		return FAULT_READ;
	case 0x90: /* STM  */ case 0xBE: /* STCM */ case 0xBA: /* CS (RMW) */
	case 0x92: /* MVI  */ case 0x94: /* NI   */ case 0x96: /* OI   */
	case 0x97: /* XI   */ case 0x93: /* TS (RMW) */
		if (ea) { *ea = s390_ea(u, ip[2] >> 4, 0,
					(long)(((ip[2] & 0x0f) << 8) | ip[3])); }
		return FAULT_WRITE;

	/* ---- SS: two storage operands D1(B1),D2(B2); si_addr's page picks the
	 * side, and that operand's EA is the byte-precise fault address ---- */
	case 0xD1: /* MVN */ case 0xD2: /* MVC */ case 0xD3: /* MVZ */
	case 0xD4: /* NC  */ case 0xD6: /* OC  */ case 0xD7: /* XC  */
	case 0xDC: /* TR  */ case 0xDE: /* ED  */ case 0xDF: /* EDMK*/ {
		unsigned long a1 = s390_ea(u, ip[2] >> 4, 0,
					   (long)(((ip[2] & 0x0f) << 8) | ip[3]));
		unsigned long a2 = s390_ea(u, ip[4] >> 4, 0,
					   (long)(((ip[4] & 0x0f) << 8) | ip[5]));
		int isdest = ((fa & ~0xfffUL) == (a1 & ~0xfffUL));
		if (ea) { *ea = isdest ? a1 : a2; }
		/* operand 1 is the destination (written); operand 2 the source */
		return isdest ? FAULT_WRITE : FAULT_READ;
	}
	case 0xD5: /* CLC */ case 0xDD: /* TRT (both operands read) */ {
		unsigned long a1 = s390_ea(u, ip[2] >> 4, 0,
					   (long)(((ip[2] & 0x0f) << 8) | ip[3]));
		unsigned long a2 = s390_ea(u, ip[4] >> 4, 0,
					   (long)(((ip[4] & 0x0f) << 8) | ip[5]));
		if (ea) { *ea = ((fa & ~0xfffUL) == (a1 & ~0xfffUL)) ? a1 : a2; }
		return FAULT_READ;
	}

	/* ---- 6-byte formats with extended opcode in byte 6; compute the operand
	 * effective address for byte precision (RXY/RSY 20-bit disp, VRX 12-bit) ---- */
	case 0xE3: {	/* RXY: D(X,B), 20-bit signed displacement */
		long d = (long)(((long)ip[4] << 12) |
				(((ip[2] & 0x0f) << 8) | ip[3]));
		if (d & 0x80000) { d -= 0x100000; }		/* sign-extend bit 19 */
		if (ea) { *ea = s390_ea(u, ip[2] >> 4, ip[1] & 0x0f, d); }
		return s390_e3(ip[5]);
	}
	case 0xEB: {	/* RSY: D(B), 20-bit signed displacement, no index */
		long d = (long)(((long)ip[4] << 12) |
				(((ip[2] & 0x0f) << 8) | ip[3]));
		if (d & 0x80000) { d -= 0x100000; }
		if (ea) { *ea = s390_ea(u, ip[2] >> 4, 0, d); }
		return s390_eb(ip[5]);
	}
	case 0xE7: {	/* vector: VRX has an index; VRS (VLM/VSTM/VLL/VSTL) does not */
		unsigned char xop = ip[5];
		unsigned int x2 = (xop == 0x36 || xop == 0x37 ||
				   xop == 0x3E || xop == 0x3F) ? 0 : (ip[1] & 0x0f);
		if (ea) { *ea = s390_ea(u, ip[2] >> 4, x2,
					(long)(((ip[2] & 0x0f) << 8) | ip[3])); }
		return s390_e7(xop);
	}

	/* ---- EX / EXRL: the storage access is the SUBJECT instruction, and the
	 * PSW points at the EX or EXRL, NOT the subject. glibc string and memory
	 * routines reach their variable-length MVC/CLC through EXRL, so this is a
	 * very common path. Resolve the subject address and classify it (one level
	 * deep only); *ea is filled from the subject operand. ---- */
	case 0x44: /* EX (RX): subject at D2(X2,B2) */
		if (depth) { return FAULT_UNKNOWN; }
		{
			unsigned int x2 = ip[1] & 0x0f;
			unsigned int b2 = ip[2] >> 4;
			long d2 = (long)(((ip[2] & 0x0f) << 8) | ip[3]);
			return s390_classify_insn(u, s, s390_ea(u, b2, x2, d2), fa, 1, ea);
		}
	case 0xC6: /* RIL: EXRL when subop 0; else relative-long read of a literal */
		if ((ip[1] & 0x0f) == 0x00) {
			long ri2;
			if (depth) { return FAULT_UNKNOWN; }
			ri2 = (long)(int)(((unsigned int)ip[2] << 24) |
					  ((unsigned int)ip[3] << 16) |
					  ((unsigned int)ip[4] << 8)  | (unsigned int)ip[5]);
			return s390_classify_insn(u, s, iaddr + 2 * ri2, fa, 1, ea);
		}
		return FAULT_READ;	/* CGRL/CHRL/CLGRL/... read a PC-relative literal */

	/* ---- RIL-b relative-long load/store (LGRL/LRL/... read; STGRL/STRL write);
	 * operand is the PC-relative literal at iaddr + 2*RI2 ---- */
	case 0xC4: {
		unsigned int sub = ip[1] & 0x0f;
		long ri2 = (long)(int)(((unsigned int)ip[2] << 24) |
				       ((unsigned int)ip[3] << 16) |
				       ((unsigned int)ip[4] << 8)  | (unsigned int)ip[5]);
		if (ea) { *ea = iaddr + 2 * ri2; }
		return (sub == 0x0B || sub == 0x0F) ? FAULT_WRITE : FAULT_READ;
	}

	/* ---- long move: operand addresses live in register pairs that ADVANCE as
	 * the move runs, so page-equality against their start fails mid-copy.
	 * Attribute to the nearer register (source and dest sit far apart), whose
	 * live value is itself the byte-precise fault address. ---- */
	case 0x0E: /* MVCL  (RR): dest=gregs[R1], src=gregs[R2] */
	case 0xA8: /* MVCLE (RS): dest=gregs[R1], src=gregs[R3] */
	{
		unsigned long dst = (unsigned long)u->uc_mcontext.gregs[ip[1] >> 4];
		unsigned long src = (unsigned long)u->uc_mcontext.gregs[ip[1] & 0x0f];
		unsigned long dd = (fa > dst) ? fa - dst : dst - fa;
		unsigned long ds = (fa > src) ? fa - src : src - fa;
		if (ds < dd) { if (ea) { *ea = src; } return FAULT_READ; }
		if (ea) { *ea = dst; }
		return FAULT_WRITE;
	}
	case 0x0F: /* CLCL  (RR): both operands read */
	case 0xA9: /* CLCLE (RS): both operands read */
	{
		unsigned long a1 = (unsigned long)u->uc_mcontext.gregs[ip[1] >> 4];
		unsigned long a2 = (unsigned long)u->uc_mcontext.gregs[ip[1] & 0x0f];
		unsigned long d1 = (fa > a1) ? fa - a1 : a1 - fa;
		unsigned long d2 = (fa > a2) ? fa - a2 : a2 - fa;
		if (ea) { *ea = (d2 < d1) ? a2 : a1; }
		return FAULT_READ;
	}
	}

	/* Unrecognised (incl. a suppressing protection fault whose PSW advanced):
	 * honest UNKNOWN rather than a wrong READ/WRITE learn. */
	return FAULT_UNKNOWN;
}

static inline unsigned int classify_fault(int signal, siginfo_t *s, ucontext_t *u)
{
	unsigned long pc = (unsigned long)u->uc_mcontext.psw.addr;
	unsigned long fa = (unsigned long)s->si_addr;
	(void)signal;

	/* Instruction-fetch fault: the PSW itself is unmapped -- decide here and
	 * do NOT dereference the PSW (that would re-fault inside the handler). */
	if (fa == pc) { return FAULT_EXEC; }

	return s390_classify_insn(u, s, pc, fa, 0, NULL);
}

static inline uintptr_t get_fault_pc(ucontext_t *u)
{
	return (uintptr_t)u->uc_mcontext.psw.addr;
}

/*
 * Byte-precise faulting data address. An s390 translation (unmapped) exception
 * reports only a PAGE-granular si_addr -- the hardware TEID does not carry the
 * byte offset within the page. We recover byte precision by decoding the
 * faulting instruction and evaluating its operand's effective address from the
 * GPRs. The computed address is trusted only when it lands in the same page the
 * kernel reported (guard against a mis-decoded operand); otherwise si_addr.
 */
static inline uintptr_t s390_fault_addr(siginfo_t *s, ucontext_t *u)
{
	unsigned long pc = (unsigned long)u->uc_mcontext.psw.addr;
	unsigned long fa = (unsigned long)s->si_addr;
	unsigned long computed = fa;

	if (fa == pc) { return (uintptr_t)fa; }		/* instruction fetch */
	s390_classify_insn(u, s, pc, fa, 0, &computed);
	if ((computed & ~0xfffUL) == (fa & ~0xfffUL)) { return (uintptr_t)computed; }
	return (uintptr_t)fa;
}

#elif defined(__sparc__) && (defined(__arch64__) || defined(__sparcv9__))

/*
 * SPARC V9 (sparc64) exposes no access type to userspace (si_code is only
 * MAPERR/ACCERR, no page-fault error code), so decode the faulting instruction.
 * si_addr is byte-precise, so no arch fault-address helper is needed.
 *
 * sparc64 Linux hands the SA_SIGINFO handler a pointer to the kernel
 * struct sigcontext -- NOT a glibc ucontext_t. uc_mcontext.mc_gregs does not
 * hold the trap registers here (empirically verified: all zero). The register
 * save is sigc_regs = { u_regs[16]; tstate; tpc; tnpc; ... }; the faulting
 * instruction address is tpc at byte offset 264 (tnpc at 272). We reinterpret
 * the incoming pointer with a minimal local struct matching that fixed ABI.
 *
 * Format-3 memory op: op==0b11 (bits 31..30); store bit op3 & 0x04 (op3 = bits
 * 24..19): set=>store, clear=>load, across integer and FP ld/st. swap/ldstub/
 * cas are read-modify-write and fall out as WRITE (fine for str/mem code).
 */
struct wsh_sparc64_sigcontext {
	unsigned char sigc_info[128];	/* off 0   : siginfo copy            */
	unsigned long u_regs[16];	/* off 128 : globals + outs          */
	unsigned long tstate;		/* off 256                           */
	unsigned long tpc;		/* off 264 : faulting instruction    */
	unsigned long tnpc;		/* off 272                           */
	unsigned int  y;
	unsigned int  fprs;
};

static inline uintptr_t sparc_trap_pc(ucontext_t *u)
{
#if defined(__sun) || defined(__sun__)
	return (uintptr_t)u->uc_mcontext.gregs[REG_PC];   /* Solaris: real ucontext_t; PC in gregs[] (sys/regset.h) */
#else
	return (uintptr_t)((const struct wsh_sparc64_sigcontext *)u)->tpc;
#endif
}

static inline unsigned int sparc_classify_opcode(uint32_t insn)
{
	unsigned int op  = insn >> 30;		/* bits 31..30 */
	unsigned int op3 = (insn >> 19) & 0x3F;	/* bits 24..19 */

	if (op != 3)				/* not a format-3 memory op */
		return FAULT_UNKNOWN;
	return (op3 & 0x04) ? FAULT_WRITE : FAULT_READ;
}

static inline unsigned int classify_fault(int signal, siginfo_t *s, ucontext_t *u)
{
	uintptr_t pc = sparc_trap_pc(u);

	/* never dereference a null/misaligned PC inside the handler */
	if (pc == 0 || (pc & 3))
		return FAULT_UNKNOWN;

	if (s->si_addr == (void *)pc)		/* exec fault */
		return FAULT_EXEC;

	return sparc_classify_opcode(*(const volatile uint32_t *)pc);
}

static inline uintptr_t get_fault_pc(ucontext_t *u)
{
	return sparc_trap_pc(u);
}

#elif defined(__loongarch__)

/*
 * LoongArch64. The kernel exposes no access-type bit to the SA_SIGINFO handler
 * (the fault cause lives in the ESTAT/BADV CSRs, not in ucontext), so -- as on
 * sparc64 and riscv -- we decode the faulting instruction to tell READ from
 * WRITE. The PC is uc_mcontext.__pc; si_addr is already byte-precise, so the
 * generic get_fault_addr() (si_addr) is correct here and needs no helper.
 *
 * LoongArch instructions are fixed 32-bit. We classify the two memory-access
 * families glibc's string/mem routines actually use:
 *   - 2RI12 (opcode = insn[31:22]): ld/st.{b,h,w,d}, ld.{bu,hu,wu}, preld,
 *     fld/fst.{s,d}, and LSX/LASX vld/vst/xvld/xvst.
 *   - 3R indexed (insn[31:24]==0x38, subcode = insn[23:15]): ldx/stx.*,
 *     fldx/fstx.*, vldx/vstx, xvldx/xvstx.
 * Anything else (ll/sc, atomics, unrecognised) is an honest FAULT_UNKNOWN
 * rather than a guessed READ/WRITE.
 */
static inline unsigned int classify_fault(int signal, siginfo_t *s, ucontext_t *u)
{
	uintptr_t pc = (uintptr_t)u->uc_mcontext.__pc;
	uint32_t insn;
	unsigned int op10, sub;
	(void)signal;

	/* Instruction-fetch fault: si_addr is the PC itself. Decide here and do
	 * NOT dereference the PC (that would re-fault inside the handler). */
	if (s->si_addr == (void *)pc)
		return FAULT_EXEC;
	if (pc == 0 || (pc & 3))
		return FAULT_UNKNOWN;

	insn = *(const volatile uint32_t *)pc;

	/* 2RI12 base / float / vector load-store: opcode is insn[31:22]. */
	op10 = (insn >> 22) & 0x3ff;
	switch (op10) {
	case 0x0a0: case 0x0a1: case 0x0a2: case 0x0a3:	/* ld.{b,h,w,d}    */
	case 0x0a8: case 0x0a9: case 0x0aa:		/* ld.{bu,hu,wu}   */
	case 0x0ab:					/* preld           */
	case 0x0ac: case 0x0ae:				/* fld.{s,d}       */
	case 0x0b0: case 0x0b2:				/* vld, xvld       */
		return FAULT_READ;
	case 0x0a4: case 0x0a5: case 0x0a6: case 0x0a7:	/* st.{b,h,w,d}    */
	case 0x0ad: case 0x0af:				/* fst.{s,d}       */
	case 0x0b1: case 0x0b3:				/* vst, xvst       */
		return FAULT_WRITE;
	}

	/* 3R indexed load-store: insn[31:24]==0x38, subcode is insn[23:15]. */
	if (((insn >> 24) & 0xff) == 0x38) {
		sub = (insn >> 15) & 0x1ff;
		switch (sub) {
		case 0x020: case 0x028: case 0x030: case 0x038:	/* stx.{b,h,w,d}  */
		case 0x070: case 0x078:				/* fstx.{s,d}     */
		case 0x088: case 0x098:				/* vstx, xvstx    */
			return FAULT_WRITE;
		case 0x000: case 0x008: case 0x010: case 0x018:	/* ldx.{b,h,w,d}  */
		case 0x040: case 0x048: case 0x050:		/* ldx.{bu,hu,wu} */
		case 0x058:					/* preldx         */
		case 0x060: case 0x068:				/* fldx.{s,d}     */
		case 0x080: case 0x090:				/* vldx, xvldx    */
			return FAULT_READ;
		}
	}

	return FAULT_UNKNOWN;
}

static inline uintptr_t get_fault_pc(ucontext_t *u)
{
	return (uintptr_t)u->uc_mcontext.__pc;
}

#else
/* Generic fallback */

static inline unsigned int classify_fault(int signal, siginfo_t *s, ucontext_t *u)
{
	(void)u;
	(void)signal;
	(void)s;
	/*
	 * Best-effort heuristic: without architecture-specific fault info,
	 * we cannot reliably distinguish read from write.
	 */
	return FAULT_UNKNOWN;
}

static inline uintptr_t get_fault_pc(ucontext_t *u)
{
	(void)u;
	return 0;
}

#endif /* architecture dispatch for classify_fault / get_fault_pc */

/*
 * Portable byte-precise faulting data address. si_addr is already byte-exact on
 * every architecture except s390, where the hardware reports only the page; on
 * s390 we decode the faulting instruction to recover the exact operand address.
 */
static inline uintptr_t get_fault_addr(siginfo_t *s, ucontext_t *u)
{
#if defined(__s390x__) || defined(__s390__)
	return s390_fault_addr(s, u);
#else
	(void)u;
	return (uintptr_t)s->si_addr;
#endif
}

#ifndef __GLIBC__
#include <dlfcn.h>

int backtrace(void **buffer, int size) {
    int count = 0;
    void *current_frame = __builtin_frame_address(0);
    
    if (!current_frame || current_frame < (void*)0x1000) {
        printf("Invalid initial frame pointer: %p\n", current_frame);
        return 0;
    }
    
    void **fp = (void**)current_frame;
    printf("Using frame pointer walking from %p\n", fp);
    
    while (fp && count < size) {
        // Enhanced validation
        if (fp < (void**)0x1000 || 
            fp >= (void**)0x800000000000UL ||
            ((uintptr_t)fp & 0x7) != 0) {  // Check alignment
            printf("Invalid frame pointer: %p\n", fp);
            break;
        }
        
        void *return_addr = fp[1];
        
        // Better return address validation
        if (!return_addr || 
            return_addr < (void*)0x1000 || 
            return_addr >= (void*)0x800000000000UL) {
            printf("Invalid return address: %p\n", return_addr);
            break;
        }
        
        // Validate this is actually in a mapped executable region
        Dl_info info;
        if (!dladdr(return_addr, &info) || !info.dli_fbase) {
            printf("Return address %p not in any mapped library\n", return_addr);
            break;
        }
        
        buffer[count++] = return_addr;
        printf("Frame %d: %p (%s)\n", count-1, return_addr, 
               info.dli_fname ? info.dli_fname : "unknown");
        
        void **next_fp = (void**)fp[0];
        if (!next_fp || next_fp <= fp || next_fp >= (void**)0x800000000000UL) {
            printf("End of stack or invalid next frame: %p\n", next_fp);
            break;
        }
        fp = next_fp;
    }
    
    printf("Collected %d valid frames\n", count);
    return count;
}

char **backtrace_symbols(void *const *buffer, int size) {
    char **result = calloc(size, sizeof(char*));
    if (!result) return NULL;
    
    for (int i = 0; i < size; i++) {
        Dl_info info;
        result[i] = malloc(512);  // Increased buffer size
        if (!result[i]) continue;
        
        if (dladdr(buffer[i], &info)) {
            if (info.dli_sname) {
                snprintf(result[i], 512, "%s(%s+0x%lx) [%p]",
                    info.dli_fname ? info.dli_fname : "?",
                    info.dli_sname,
                    (char*)buffer[i] - (char*)info.dli_saddr,
                    buffer[i]);
            } else {
                snprintf(result[i], 512, "%s(+0x%lx) [%p]",
                    info.dli_fname ? info.dli_fname : "?",
                    (char*)buffer[i] - (char*)info.dli_fbase,
                    buffer[i]);
            }
        } else {
            snprintf(result[i], 512, "[%p]", buffer[i]);
        }
    }
    return result;
}
#endif

/**
* Bruteforce valid memory mapping ranges
*/
int bfmap(lua_State * L)
{
	unsigned long int pcounter = 0;
	unsigned int page_size = 4096;

	unsigned long long int i = 0, j = 0, r = 0;

	printf(GREEN "\n   Memory segments\n\n");

	for (r = 0; r < sizeof(ranges) / sizeof(range_t); r++) {
		for (i = ranges[r].min; i < ranges[r].max; i += page_size) {

			if (pcounter++ == 10000) {
				pcounter = 0;
				printf("  %016llx\r", i);
			}

			if (msync((void *) i, page_size, MS_ASYNC)) {
				continue;
			}	// Invalid page

			// We found a valid page, find length of mapping
			for (j = 0; j < 0x100000000; j += page_size) {
				if (msync((void *) i + j, page_size, 0)) {
					break;
				}
			}
			printf(NORMAL "  %016llx-%016llx\n" GREEN, i, i + j);
			i += j;
		}
	}
	printf(NORMAL "                       \r\n");
	return 0;
}

/**
* Get permissions in human readable format
*/
int ptoh(int perms, char hperms[])
{
	snprintf(hperms, 5, "%s%s%s", (perms & 0x04) ? "r" : "-", (perms & 0x02) ? "w" : "-", (perms & 0x01) ? "x" : "-");
	return 0;
}

/**
* Print information on a given function
*/
void info_function(void *addr)
{
	Dl_info dli;
	dladdr(addr, &dli);
	printf(" -- %s() = %p	from %s:%p\n", dli.dli_sname, dli.dli_saddr, dli.dli_fname, dli.dli_fbase);
}

/**
* Fatal error : print an error message and exit with error
*/
void fatal_error(lua_State * L, char *msg)
{
	fprintf(stderr, "\nFATAL ERROR:\n  %s: %s\n\n", msg, lua_tostring(L, -1));
	_Exit(EXIT_FAILURE);
}

/**
* Simple hexdump routine
*/
void hexdump(uint8_t * data, size_t size, size_t colorstart, size_t color_len)
{
	size_t i = 0, j = 0;

	for (j = 0; j < size; j += 16) {

		// Highlight offset in greed
		if (wsh->opt_hollywood) {
			printf(GREEN);
		}
		printf("%p    ", data + j);

		if (wsh->opt_hollywood) {
			printf(NORMAL);
		}

		for (i = j; i < j + 16; i++) {

			// Highlight match in red
			if ((wsh->opt_hollywood) && (color_len) && (colorstart == i)) {
				printf(RED);
			}
			if ((wsh->opt_hollywood) && (color_len) && (colorstart + color_len == i)) {
				printf(NORMAL);
			}

			if (i < size) {
				printf("%02x ", data[i] & 255);
			} else {
				printf("   ");
			}
		}

		printf("   ");

		for (i = j; i < j + 16; i++) {

			// Highlight match in red
			if ((wsh->opt_hollywood) && (color_len) && (colorstart == i)) {
				printf(RED);
			}
			if ((wsh->opt_hollywood) && (color_len) && (colorstart + color_len == i)) {
				printf(NORMAL);
			}

			if (i < size)
				putchar(32 <= (data[i] & 127) && (data[i] & 127) < 127 ? data[i] & 127 : '.');
			else
				putchar(' ');
		}
		putchar('\n');
	}
}

/**
* Resolve the address of a symbol within a given library
*/
static unsigned long int resolve_addr(char *symbol, char *libname)
{
	unsigned long int ret = 0;
	struct link_map *handle = 0;
	Dl_info dli;

	if ((!symbol) || (!*symbol)) {
		return -1;
	}

	handle = dlopen(libname, wsh->opt_global ? RTLD_NOW | RTLD_GLOBAL : RTLD_NOW);
	if (!handle) {
#if defined(__sun) || defined(__sun__)
		return 0;	/* Solaris: skip un-dlopenable libs (e.g. ld.so.1, DF_1_NOOPEN) instead of aborting */
#else
		fprintf(stderr, "ERROR: %s\n", dlerror());
		_Exit(EXIT_FAILURE);
#endif
	}

	dlerror();		/* Clear any existing error */

	ret = (unsigned long int) dlsym(handle, symbol);

	if (!ret) {
#ifdef PEDANTIC_WARNINGS
		char *err = 0;
		err = dlerror();

		if (err) {
			fprintf(stderr, "ERROR: %s\n", err);
			//_Exit(EXIT_FAILURE);
		}
#endif
		/* Ignore the symbol */
		dlclose(handle);

		return -1;
	}


	// Is it the correct lib ?
	if (dladdr((void *) ret, &dli) && (dli.dli_fname) && (libname) && (strlen(libname)) && (strncmp(libname, dli.dli_fname, strlen(libname)))) {
		ret = -1;
	}

	dlclose(handle);

	return ret;
}

/**
* Return symbol binding type in human readable format
*/
char *symbol_tobind(int n)
{
	switch (n) {
	case 0:
		return "Local";
	case 1:
		return "Global";
	case 2:
		return "Weak";
	case 10:
		return "Unique";
	case 11:
		return "Secondary";
	default:
		break;
	}

	return "Default";
}

/**
* Return symbol type in human readable format
*/
char *symbol_totype(int n)
{
	switch (n) {
	case 0:
		return "Notype";
	case 1:
		return "Object";
	case 2:
	case STT_GNU_IFUNC:
		return "Function";
	case 3:
		return "SECTION";
	case 4:
		return "File";
	case 5:
		return "Common";
	case 6:
		return "TLS";
	default:
		break;
	}

	return "Default";
}

unsigned int ltrace(void)
{
	return 0;
}


/**
* Scan a symbol, save it to linked list
*
* bind_hint: ELF binding (STB_*) of the symbol as read from the library's
* own .dynsym, or -1 if unknown. dladdr1() returns the symbol table entry
* of *whichever* alias the dynamic linker picks for an address, so for weak
* aliases (e.g. aarch64 glibc: bcmp/memcmp, index/strchr, rindex/strrchr)
* the binding it reports belongs to a different name. When the caller knows
* the real binding, it must win: public_symbol_from_addr() relies on it to
* prefer the standard (Global) name over its weak alias.
*/
int scan_symbol(char *symbol, char *libname, int bind_hint)
{
	struct link_map *handle;
	Dl_info dli;
	Elf_Sym *s = 0;
	char *htype = 0, *hbind = 0;
	unsigned long int ret = 0;
	unsigned int stype = 0, sbind = 0;
	int retv = 0;

	handle = dlopen(libname, wsh->opt_global ? RTLD_NOW | RTLD_GLOBAL : RTLD_NOW);
	if (!handle) {
#if defined(__sun) || defined(__sun__)
		return 0;	/* Solaris: skip un-dlopenable libs (e.g. ld.so.1, DF_1_NOOPEN) instead of aborting */
#else
		fprintf(stderr, "ERROR: %s\n", dlerror());
		_Exit(EXIT_FAILURE);
#endif
	}

	dlerror();		/* Clear any existing error */

	ret = (unsigned long int) dlsym(handle, symbol);

#ifdef __GLIBC__
	if ((dladdr1((void*)ret, &dli, (void **) &s, RTLD_DL_SYMENT))&&(s)) {

		stype = ELF_ST_TYPE(s->st_info);
		htype = symbol_totype(stype);

		// s may describe another alias at the same address: trust the
		// caller's binding for *this* name when it has one.
		sbind = (bind_hint >= 0) ? (unsigned int)bind_hint : ELF_ST_BIND(s->st_info);
		hbind = symbol_tobind(sbind);

		retv = add_symbol(symbol, libname, htype, hbind, s->st_value, s->st_size, ret);
		if(retv){return retv;}
	} else if (ret) {
		/*
		 * IFUNC-resolved (or otherwise dladdr1-opaque) address. dlsym() gave a
		 * valid runtime address but dladdr1() cannot describe it -- the glibc
		 * case where the selected mem/str variant is a hidden/vector impl
		 * (s390x STRCPY_Z13, ppc64 POWER variants, x86 __*_avx*). scan_syms()
		 * has already created the callable Lua global, so without a matching
		 * add_symbol() the function is CALLABLE but UNNAMED, and a fault in it
		 * yields "SIG ?" with no TAG under loadbin(). Register the PUBLIC name
		 * at the resolved address so fault attribution works. Only fires when
		 * the dladdr1 path above did NOT add the symbol, so targets that
		 * already resolve cleanly are unaffected.
		 */
		sbind = (bind_hint >= 0) ? (unsigned int)bind_hint : (unsigned int)STB_GLOBAL;
		hbind = symbol_tobind(sbind);
		retv = add_symbol(symbol, libname, "Function", hbind, ret, 0, ret);
		if(retv){return retv;}
#else
	if (dladdr((void*)ret, &dli)) {
		stype = 2; // Assume STT_FUNC
		htype = symbol_totype(stype);
		sbind = (bind_hint >= 0) ? (unsigned int)bind_hint : 1; // Default: assume global
		hbind = symbol_tobind(sbind);

		retv = add_symbol(symbol, libname, htype, hbind, (unsigned long)ret - (unsigned long)dli.dli_fbase, 0, ret); // size=0
#endif
	}

	dlclose(handle);
	return 0;
}

/**
* Shell autocompletion routine
*/
void completion(const char *buf, linenoiseCompletions * lc)
{
	/**
	* We want to add the next word uppon 'tab' completion,
	* exposing all the internally available keywords dynamically
	*/
	char *opt, *word = 0;
	unsigned int n = 0, i = 0;
	unsigned int p = 0, w = 0;

	n = strlen(buf);
	switch (n) {
	case 0:
		// No letter given, add default commands to completion options
		for (i = 0; i < sizeof(default_options) / sizeof(char *); i++) {
			linenoiseAddCompletion(lc, default_options[i]);
		}

		// Add reflected symbols
		symbols_t *s, *stmp;
		DL_FOREACH_SAFE(wsh->symbols, s, stmp) {
			linenoiseAddCompletion(lc, s->symbol);
		}

		return;
		break;
	default:// Input buffer is non empty:
		// the n first characters need to stay,
		// the last word needs to be completed with possible options
		opt = strdup(buf);
		// find position of last word
		for (p = strlen(opt); p > 0; p--) {
			if ((opt[p] == 0x20)||(opt[p] == 0x28)) {
				w = p + 1;
				break;
			}
		}
		// last word now starts at opt[w]
		word = opt + w;

		if (strlen(word) == n) {	// There is no space in input tokens : it is a single command, add all those that match

			// Add core functions
			for (i = 0; i < sizeof(default_options) / sizeof(char *); i++) {
				if (!strncmp(buf, default_options[i], strlen(buf))) {
					linenoiseAddCompletion(lc, default_options[i]);
				}
			}

			// Add all lua default functions
			for (i = 0; i < sizeof(lua_default_functions) / sizeof(char *); i++) {
				if (!strncmp(buf, lua_default_functions[i], strlen(buf))) {
					linenoiseAddCompletion(lc, lua_default_functions[i]);
				}
			}

			// Add reflected symbols
			symbols_t *s, *stmp;
			DL_FOREACH_SAFE(wsh->symbols, s, stmp) {
				if (!strncmp(buf, s->symbol, strlen(buf))) {
					linenoiseAddCompletion(lc, s->symbol);
				}
			}

		} else {	// There is more than one word in this command
				//TODO
		}
		break;
	}

}

/**
* Disable ASLR
*/
int disable_aslr(void)
{
	int fd = 0;
	char c = 0x30;

	fd = open(PROC_ASLR_PATH, O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "ERROR : open(%s, O_RDWR) %s\n", PROC_ASLR_PATH, strerror(errno));
		return -1;
	}
	write(fd, &c, 1);
	close(fd);
	return 0;
}

/**
* Enable ASLR
*/
int enable_aslr(void)
{
	int fd = 0;
	char c = 0x32;

	fd = open(PROC_ASLR_PATH, O_RDWR);
	if (fd < 0) {
		fprintf(stderr, "ERROR : open(%s,O_RDWR) %s\n", PROC_ASLR_PATH, strerror(errno));
		return -1;
	}
	write(fd, &c, 1);
	close(fd);
	return 0;
}

/**
* Display detailed help
*/
int detailed_help(char *name)
{
	unsigned int i = 0;

	/**
	* Search command
	*/
	for(i=0 ; i < sizeof(cmdhelp)/sizeof(help_t) ; i++){
		if(!strncmp(cmdhelp[i].name, name, strlen(cmdhelp[i].name))){
			printf("\n\tWSH HELP FOR COMMAND %s\n\n\n", name);
			printf("NAME\n\n\t%s\n\nSYNOPSIS\n\n\t%s %s\n\nDESCRIPTION\n\n\t%s\n\nRETURN VALUES\n\n\t%s\n\n\n", cmdhelp[i].name, cmdhelp[i].name, cmdhelp[i].proto, cmdhelp[i].descr, cmdhelp[i].retval);
			return 0;
		}
	}

	/**
	* Search function
	*/
	for(i=0 ; i < sizeof(fcnhelp)/sizeof(help_t) ; i++){
		if(!strncmp(fcnhelp[i].name, name, strlen(fcnhelp[i].name))){
			printf("\n\tWSH HELP FOR FUNCTION %s\n\n\n", name);
			printf("NAME\n\n\t%s\n\nSYNOPSIS\n\n\t%s%s(%s)\n\nDESCRIPTION\n\n\t%s\n\nRETURN VALUES\n\n\t%s\n\n\n", fcnhelp[i].name, fcnhelp[i].protoprefix, fcnhelp[i].name, fcnhelp[i].proto, fcnhelp[i].descr, fcnhelp[i].retval);
			return 0;
		}
	}

	printf("ERROR:\tNo help available for function %s()\n", name);
	return 0;
}

/**
* Display help
*/
int help(lua_State * L)
{
	const char *arg = 0;

	if (lua_isstring(L, 1)) {
		arg = luaL_checkstring(L, 1);
		detailed_help((char *) arg);
	} else {
		printf("  [Shell commands]\n\n\thelp, quit, exit, shell, exec, clear\n\n");
		printf("  [Functions]\n\n");
		printf(" + basic:\n\thelp(), man()\n\n");
		printf(" + memory display:\n\t hexdump(), hex_dump(), hex()\n\n");
		printf(" + memory maps:\n\tshdrs(), phdrs(), map(), procmap(), bfmap()\n\n");
		printf(" + symbols:\n\tsymbols(), functions(), objects(), info(), search(), headers()\n\n");
		printf(" + memory search:\n\tgrep(), grepptr()\n\n");
		printf(" + load libraries:\n\tloadbin(), libs(), entrypoints(), rescan()\n\n");
		printf(" + code execution:\n\tlibcall()\n\n");
		printf(" + buffer manipulation:\n\txalloc(), ralloc(), xfree(), balloc(), bset(), bget(), rdstr(), rdnum()\n\n");
		printf(" + control flow:\n\t breakpoint(), bp()\n\n");
		printf(" + system settings:\n\tenableaslr(), disableaslr()\n\n");
		printf(" + settings:\n\t verbose(), hollywood()\n\n");
		printf(" + disassembly: disasm(), disasm_sym()\n\n");
		printf(" + architecture management: arch_set(), arch_info(), arch_list()\n\n");
		printf(" + structure manipulation: lua2c(), struct2c(), memory2c(), load_struct_def(), ptr2struct()\n\n");
		printf(" + advanced:\n\tltrace()\n\nTry help(\"cmdname\") for detailed usage on command cmdname.\n\n");
	}
	return 0;
}

/**
* Decode Segment flags
*/
char *decode_flags(unsigned int flags)
{
	char message[20];
	unsigned int pf_x = (flags & 0x1);
	unsigned int pf_w = (flags & 0x2);
	unsigned int pf_r = (flags & 0x4);

	memset(message, 0x00, 20);
	if (pf_r){
		strcat(message, "r");
	}else{
		strcat(message, "-");
	}
	if (pf_w){
		strcat(message, "w");
	}else{
		strcat(message, "-");
	}
	if (pf_x){
		strcat(message, "x");
	}else{
		strcat(message, "-");
	}
	return strdup(message);
}

/**
* Decode Segment type
*/
char *decode_type(unsigned int type)
{
	char *ret = 0;

	switch (type) {
	case 0:
		return "PT_NULL";
		break;
	case 1:
		return "PT_LOAD";
		break;
	case 2:
		return "PT_DYNAMIC";
		break;
	case 3:
		return "PT_INTERP";
		break;
	case 4:
		return "PT_NOTE";
		break;
	case 5:
		return "PT_SHLIB";
		break;
	case 6:
		return "PT_PHDR";
		break;
	case 7:
		return "PT_TLS";
		break;
	case 8:
		return "PT_NUM";
		break;
	case 0x6474e550:
		return "PT_GNU_EH_FRAME";
		break;
	case 0x6474e551:
		return "PT_GNU_STACK";
		break;
	case 0x6474e552:
		return "PT_GNU_RELRO";
		break;

	case 0x6474e553:
		return "PT_GNU_PROPERTY";
		break;

	default:
		ret = calloc(1, 200);
		snprintf(ret, 199, "Unknown: 0x%x\n", type);
		return ret;	// leak
		break;
	}
}

/**
* Callback function to parse Program headers (ELF Segments)
*/
int phdr_callback(struct dl_phdr_info *info, size_t size, void *data)
{
	char *pflags = 0, *ptype = 0;
	const char *fname = 0;
	Elf_Phdr *p = 0;
	int j = 0;

	if (wsh->opt_verbose) {
		printf("DEBUG: phdr_callback - name='%s', addr=%p, phnum=%d\n", 
			info->dlpi_name ? info->dlpi_name : "(null)", 
			(void*)info->dlpi_addr, info->dlpi_phnum);
	}

	for (j = 0; j < info->dlpi_phnum; j++) {
		p = (Elf_Phdr *) &info->dlpi_phdr[j];

		pflags = p ? decode_flags(p->p_flags) : 0;
		ptype = decode_type(p->p_type);
		fname = info->dlpi_name;
		if((!fname)||(strlen(fname) < 2)){
			// On musl, the main program has dlpi_name="" or "/proc/self/exe"
			// Don't skip it - use a reasonable name instead
			if(info->dlpi_addr != 0) {  // This is likely the main program
				fname = wsh->selflib ? wsh->selflib : "[main]";
		    	} else {
				if(info->dlpi_addr + p->p_vaddr >= 0x7fd000000000){
					fname = "[vdso]";
				} else {
					fname = "[unknown]";
				}
		    	}
		}

		// Save segment
		segment_add(info->dlpi_addr + p->p_vaddr, p->p_memsz, pflags, fname, ptype, p->p_flags);
	}

	return 0;
}

/**
* Add a symbol to linked list
*/
int add_symbol(char *symbol, char *libname, char *htype, char *hbind, unsigned long value, unsigned int size, unsigned long int addr)
{
	symbols_t *s = 0;
	symbols_t *si = 0, *stmp = 0, *res = 0;

	s = calloc(1, sizeof(symbols_t));
	if(!s){ fprintf(stderr, "Error: calloc() = %s\n", strerror(errno)); return -1; }
	s->addr = addr;
	s->symbol = strdup(symbol ? symbol : "");
	s->size = size;
	s->value = value;
	s->libname = strdup(libname ? libname : "");
	s->htype = strdup(htype);
	s->hbind = strdup(hbind);

	// search this element in linked list
	DL_FOREACH_SAFE(wsh->symbols, si, stmp) {
		// same symbol name
		if((!strncmp(si->symbol,s->symbol,strlen(si->symbol)))&&(strlen(si->symbol) == strlen(s->symbol))){
			res = si;
		}
	}
	if(res){ return 1; } // already in linked list

	DL_APPEND(wsh->symbols, s);
	return 0;
}


/**
* Add a section to linked list
*/
void section_add(unsigned long int addr, unsigned long int size, char *libname, char *name, char *perms, int flags)
{
	sections_t *s = 0;

	s = calloc(1, sizeof(sections_t));
	if(!s){ fprintf(stderr, "Error: calloc() = %s\n", strerror(errno)); return; }
	s->addr = addr;
	s->size = size;
	s->flags = flags;
	s->libname = strdup(libname);
	s->name = strdup(name);
	s->perms = strdup(perms);

	DL_APPEND(wsh->shdrs, s);
}

/**
* Add a segment to linked list
*/
void segment_add(unsigned long int addr, unsigned long int size, char *perms, char *fname, char *ptype, int flags)
{
	segments_t *s = 0;

	s = calloc(1, sizeof(segments_t));
	if(!s){ fprintf(stderr, "Error: calloc() = %s\n", strerror(errno)); return; }
	s->addr = addr;
	s->size = size;
	s->flags = flags;
	s->libname = strdup(fname);
	s->perms = strdup(perms);
	s->type = strdup(ptype);

	DL_APPEND(wsh->phdrs, s);
}

/**
* Add an entry point to linked list
*/
void entry_point_add(unsigned long long int addr, char *fname)
{
	eps_t *s = 0;

	s = calloc(1, sizeof(eps_t));
	s->name = strdup(fname);
	s->addr = addr;

	DL_APPEND(wsh->eps, s);
}

/**
* Parse a section from an ELF
*/
void scan_section(Elf_Shdr * shdr, char *strTab, int shnum, char *fname, unsigned long int baseaddr)
{
	int i = 0;
	char hperms[5];

	for (i = 0; i < shnum; i++) {
		memset(hperms, 0x00, 5);
		snprintf(hperms, 5, "%s%s%s", (shdr[i].sh_flags & 0x02) ? "r" : "-", (shdr[i].sh_flags & 0x01) ? "w" : "-", (shdr[i].sh_flags & 0x04) ? "x" : "-");

		if(shdr[i].sh_addr){
			section_add(shdr[i].sh_addr + baseaddr, shdr[i].sh_size, fname, &strTab[shdr[i].sh_name], hperms, shdr[i].sh_flags);
		}
	}
}

/**
* Parse all sections from an ELF
*/
int scan_sections(char *fname, unsigned long int baseaddr)
{
	void *data = 0;
	Elf_Ehdr *elf = 0;
	Elf_Shdr *shdr = 0;
	int fd = 0;
	char *strtab = 0;

	fd = open(fname, O_RDONLY);
	data = mmap(NULL, lseek(fd, 0, SEEK_END), PROT_READ, MAP_SHARED, fd, 0);
	elf = (Elf_Ehdr *) data;
	if(elf == (void*)-1){ return -1; }

	entry_point_add(elf->e_entry + baseaddr, fname);

	shdr = (Elf_Shdr *) (data + elf->e_shoff);
	strtab = (char *) (data + shdr[elf->e_shstrndx].sh_offset);
	scan_section(shdr, strtab, elf->e_shnum, fname, baseaddr);
	close(fd);
	return 0;
}

/**
* Callback function to parse Section headers (ELF Sections)
*/
int shdr_callback(struct dl_phdr_info *info, size_t size, void *data)
{
	const char *libname = info->dlpi_name;
#if defined(__sun) || defined(__sun__)
	if (libname) { const char *b = strrchr(libname, 47); b = b ? b + 1 : libname;
		if (strncmp(b, "ld.so", 5) == 0) return 0; }
#endif
	if((!libname) || (strlen(libname) < 2)){
		// On musl, main program might have empty or short name
		// Use selflib or a default name instead of skipping
		libname = wsh->selflib ? wsh->selflib : "/proc/self/exe";
	}
	scan_sections(libname, info->dlpi_addr);

	return 0;
}

/**
* Display Program headers (ELF Segments)
*/
int phdrs(lua_State * L)
{
	print_phdrs();
	return 0;
}

/**
* Find section from address
*/
sections_t *section_from_addr(unsigned long int addr)
{
	sections_t *s = 0, *stmp = 0, *res = 0;

	DL_FOREACH_SAFE(wsh->shdrs, s, stmp) {
		if((s->addr <= addr)&&(s->addr + s->size >= addr)){
			res = s;
		}
	}
	return res;
}

/**
* Find segment from address
*/
segments_t *segment_from_addr(unsigned long int addr)
{
	segments_t *s = 0, *stmp = 0, *res = 0;

	DL_FOREACH_SAFE(wsh->phdrs, s, stmp) {
		if((s->addr <= addr)&&(s->addr + s->size >= addr)){
			res = s;
		}
	}
	return res;
}

/**
* Return a symbol from an address
*/
symbols_t *symbol_from_addr(unsigned long int addr)
{
	symbols_t *s = 0, *stmp = 0, *res = 0;

	DL_FOREACH_SAFE(wsh->symbols, s, stmp) {
		if((s->addr <= addr)&&(s->addr + s->size >= addr)){
			res = s;
		}
	}
	return res;
}

/**
* Return the data/object symbol (global variable) covering an address.
*
* Restricted to STT_OBJECT symbols with a non-zero size, and returns the
* tightest enclosing one so nested/overlapping symbols resolve to the most
* specific variable. Returns NULL when no object symbol covers the address --
* e.g. a stripped binary whose .symtab is gone and whose variable is not an
* exported dynamic symbol; the caller then falls back to section+offset.
*/
symbols_t *object_from_addr(unsigned long int addr)
{
	symbols_t *s = 0, *stmp = 0, *res = 0;

	DL_FOREACH_SAFE(wsh->symbols, s, stmp) {
		if (s->htype && !strncmp(s->htype, "Object", 6) && s->size &&
		    addr >= s->addr && addr < s->addr + s->size) {
			if (!res || s->size < res->size) {
				res = s;
			}
		}
	}
	return res;
}

/**
* Return a symbol from its name
*/
symbols_t *symbol_from_name(char *fname)
{
	symbols_t *s = 0, *stmp = 0;

	DL_FOREACH_SAFE(wsh->symbols, s, stmp) {
		if(!strncmp(fname,s->symbol,strlen(fname))){
			return s;
		}
	}
	return NULL;
}

/**
* Return the "public" symbol at an exact address.
*
* When multiple symbols share the same address (common with IFUNC-resolved
* functions: e.g. memcpy and __memmove_evex_unaligned_erms both point to the
* same entry), prefer the user-facing name: Global binding, no leading
* double-underscore prefix, shorter name.
*/
static symbols_t *public_symbol_from_addr(unsigned long int addr)
{
	symbols_t *s = 0, *stmp = 0, *res = 0;

	DL_FOREACH_SAFE(wsh->symbols, s, stmp) {
		if (s->addr != addr) { continue; }
		if (!res) { res = s; continue; }

		int s_global = (s->hbind && !strncmp(s->hbind, "Global", 6));
		int r_global = (res->hbind && !strncmp(res->hbind, "Global", 6));
		if (s_global && !r_global) { res = s; continue; }
		if (!s_global && r_global) { continue; }

		int s_internal = (s->symbol && s->symbol[0] == '_' && s->symbol[1] == '_');
		int r_internal = (res->symbol && res->symbol[0] == '_' && res->symbol[1] == '_');
		if (!s_internal && r_internal) { res = s; continue; }
		if (s_internal && !r_internal) { continue; }

		if (strlen(s->symbol) < strlen(res->symbol)) { res = s; }
	}
	return res;
}


/**
* Generate headers
*/
/**
* Recover the public symbol for a resolved GNU IFUNC address.
*
* On glibc the hot mem/str functions (memcpy, strlen, ...) are
* STT_GNU_IFUNC: dlsym()/the PLT resolve them to a hidden CPU-specific
* variant (__memcpy_avx_unaligned_erms, ...) with no public .dynsym entry,
* so dladdr()/symbol_from_addr() on the *resolved* address return nothing.
* The oracle calls libcall(dlsym(NULL,name), ...), so arg[0] is exactly that
* resolved address: reverse-map it to the standard name by matching
* dlsym(RTLD_DEFAULT,name) over indirect_function_names[], then return that
* name's already-reflected record. Additive fallback: only used when the
* address-based lookups miss, so non-IFUNC / non-glibc paths never reach it.
*/
extern const char *indirect_function_names[];
static symbols_t *ifunc_symbol_from_resolved_addr(unsigned long int addr)
{
#ifdef __GLIBC__
	if (!addr) { return NULL; }
	for (const char **n = indirect_function_names; *n; n++) {
		if ((unsigned long int)(uintptr_t)dlsym(RTLD_DEFAULT, *n) == addr) {
			return symbol_from_name((char *)*n);
		}
	}
#else
	(void)addr;
#endif
	return NULL;
}


int headers(lua_State * L)
{
	symbols_t *s = 0, *stmp = 0;
	unsigned int scount = 0;

	char *libname = 0;

	read_arg1(libname);

	printf("/**\n*\n* Automatically generated by the Witchcraft Compiler Collection %s\n\n\n", WVERSION);

	/**
	* generate headers for imported objects
	*/
	printf("/**\n* Imported objects\n**/\n");
	DL_FOREACH_SAFE(wsh->symbols, s, stmp) {

		if((!libname)||(strstr(s->libname, libname))){
			if(!strncmp(s->htype,"Object",6)){
				scount++;
				printf("extern void *%s;\n", s->symbol);
			}
		}
	}

	/**
	* generate forward prototypes for imported functions
	*/
	printf("\n\n/**\n* Imported functions\n**/\n");
	DL_FOREACH_SAFE(wsh->symbols, s, stmp) {

		if((!libname)||(strstr(s->libname, libname))){
			if(strncmp(s->htype,"Object",6)){
				if(strncmp(s->symbol, "main", 5)){
					printf("void *%s();\n", s->symbol);
				}
			}
		}
	}

	return 0;
}


/**
* Empty linked list of symbols
*/
int empty_symbols(void)
{
	symbols_t *s = 0, *stmp = 0;

	DL_FOREACH_SAFE(wsh->symbols, s, stmp) {
			DL_DELETE(wsh->symbols, s);
			free(s->symbol);
			free(s->hbind);
			free(s->libname);
			free(s->htype);
			free(s);

	}

	return 0;
}

/**
* Empty linked list of segments
*/
int empty_phdrs(void)
{
	segments_t *s = 0, *stmp = 0;

	DL_FOREACH_SAFE(wsh->phdrs, s, stmp) {
			DL_DELETE(wsh->phdrs, s);

			free(s->type);
			free(s->libname);
			free(s->perms);
			free(s);

	}

	return 0;
}

/**
* Empty linked list of sections
*/
int empty_shdrs(void)
{
	sections_t *s = 0, *stmp = 0;

	DL_FOREACH_SAFE(wsh->shdrs, s, stmp) {
			DL_DELETE(wsh->shdrs, s);

			free(s->name);
			free(s->libname);
			free(s->perms);
			free(s);
	}

	return 0;
}

/**
* Empty linked list of entry points
*/
int empty_eps(void)
{
	eps_t *s = 0, *stmp = 0;

	DL_FOREACH_SAFE(wsh->eps, s, stmp) {
			DL_DELETE(wsh->eps, s);

			free(s->name);
			free(s);
	}

	return 0;
}

/**
* Display program headers (ELF Segments)
*/
int print_phdrs(void)
{
	char *lastlib = "";
	segments_t *s = 0, *stmp = 0;
	unsigned int scount = 0;
	DL_COUNT(wsh->phdrs, s, scount);

	printf(" -- Total: %u segments\n", scount);	

	DL_FOREACH_SAFE(wsh->phdrs, s, stmp) {
			if(strncmp(lastlib,s->libname,strlen(lastlib))){
				printf("\n");
			}
			lastlib = s->libname;
			char *pcolor = DARKGRAY;	// NORMAL

			switch (s->flags) {
			case 4:	// r--
				pcolor = GREEN;
				break;
			case 6:	// rw-
				pcolor = BLUE;
				break;
			case 5:	// r-x
				pcolor = RED;
				break;
			case 7:	// rwx
				pcolor = MAGENTA;
				break;
			default:
				break;
			}

			if(s->size == 0){
				pcolor = DARKGRAY;
			}


			if(wsh->opt_hollywood){
				printf(NORMAL "%012lx-%012lx%s\t%s\t%lu\t%s\t%s"NORMAL"\n", s->addr, s->addr + s->size,
					pcolor, s->perms, s->size, s->libname, s->type);
			}else{
				printf("%012lx-%012lx\t%s\t%lu\t%s\t%s\n", s->addr, s->addr + s->size,
					s->perms, s->size, s->libname, s->type);
			}
	}

	printf("\n");
	printf(" -- Total: %u segments\n", scount);	

	return 0;
}

const char* indirect_function_names[] = {
	"__gettimeofday",
	"__memcmpeq",
	"__memcpy_chk",
	"__memmove_chk",
	"__mempcpy",
	"__mempcpy_chk",
	"__memset_chk",
	"__rawmemchr",
	"__stpcpy",
	"__stpncpy",
	"__strcasecmp",
	"__strcasecmp_l",
	"__strncasecmp_l",
	"__wmemset_chk",
	"bcmp",
	"gettimeofday",
	"index",
	"memchr",
	"memcmp",
	"memcpy",
	"memmove",
	"mempcpy",
	"memrchr",
	"memset",
	"rawmemchr",
	"rindex",
	"stpcpy",
	"stpncpy",
	"strcasecmp",
	"strcasecmp_l",
	"strcat",
	"strchr",
	"strchrnul",
	"strcmp",
	"strcpy",
	"strcspn",
	"strlen",
	"strncasecmp",
	"strncasecmp_l",
	"strncat",
	"strncmp",
	"strncpy",
	"strnlen",
	"strpbrk",
	"strrchr",
	"strspn",
	"strstr",
	"time",
	"wcschr",
	"wcscmp",
	"wcscpy",
	"wcslen",
	"wcsncmp",
	"wcsnlen",
	"wcsrchr",
	"wmemchr",
	"wmemcmp",
	"wmemset",
	NULL
};

#define MAX_NUM_IMPL 256

//From "include/ifunc-impl-list.h"
struct libc_ifunc_impl
{
  /* The name of function to be tested.  */
  const char *name;
  /* The address of function to be tested.  */
  void (*fn) (void);
  /* True if this implementation is usable on this machine.  */
  bool usable;
};

extern size_t __libc_ifunc_impl_list (const char *name, struct libc_ifunc_impl *array, size_t max);


#ifdef __GLIBC__
/**
* Return the ELF binding (STB_*) of symbol 'name' as exported by the loaded
* object 'lm', or -1 if it cannot be found. Looks the name up in the object's
* own .dynsym through DT_GNU_HASH (or DT_HASH, e.g. on MIPS), so it does not
* depend on which alias dladdr() would report for a shared address.
*/
static int dynsym_bind_by_name(struct link_map *lm, const char *name)
{
	ElfW(Dyn) *d = 0;
	ElfW(Sym) *symtab = 0;
	const char *strtab = 0;
	const uint32_t *gnuhash = 0, *sysvhash = 0;

	if (!lm || !lm->l_ld || !name) { return -1; }

	for (d = lm->l_ld; d->d_tag != DT_NULL; d++) {
		// Some architectures (RISC-V, MIPS) keep .dynamic read-only:
		// d_ptr is then still an unrelocated offset from the load base.
		uintptr_t p = (uintptr_t) d->d_un.d_ptr;
		if (p < (uintptr_t) lm->l_addr) { p += (uintptr_t) lm->l_addr; }

		switch (d->d_tag) {
		case DT_SYMTAB:   symtab   = (ElfW(Sym) *) p; break;
		case DT_STRTAB:   strtab   = (const char *) p; break;
		case DT_GNU_HASH: gnuhash  = (const uint32_t *) p; break;
		case DT_HASH:     sysvhash = (const uint32_t *) p; break;
		default: break;
		}
	}
	if (!symtab || !strtab) { return -1; }

	if (gnuhash) {
		uint32_t nbuckets = gnuhash[0], symoffset = gnuhash[1], bloom_size = gnuhash[2];
		const uint32_t *buckets = (const uint32_t *) ((const ElfW(Addr) *) &gnuhash[4] + bloom_size);
		const uint32_t *chain = buckets + nbuckets;
		uint32_t h = 5381, idx = 0;
		const unsigned char *c = (const unsigned char *) name;

		if (!nbuckets) { return -1; }
		while (*c) { h = (h << 5) + h + *c++; }

		idx = buckets[h % nbuckets];
		if (idx < symoffset) { return -1; }
		for (;; idx++) {
			uint32_t ch = chain[idx - symoffset];
			if (((h | 1) == (ch | 1)) && !strcmp(name, strtab + symtab[idx].st_name)) {
				return ELF_ST_BIND(symtab[idx].st_info);
			}
			if (ch & 1) { break; }
		}
		return -1;
	}

	if (sysvhash) {
		uint32_t nbucket = sysvhash[0], h = 0, g = 0, idx = 0;
		const uint32_t *bucket = &sysvhash[2], *chain = &sysvhash[2 + nbucket];
		const unsigned char *c = (const unsigned char *) name;

		if (!nbucket) { return -1; }
		while (*c) {
			h = (h << 4) + *c++;
			g = h & 0xf0000000;
			if (g) { h ^= g >> 24; }
			h &= ~g;
		}
		for (idx = bucket[h % nbucket]; idx != STN_UNDEF; idx = chain[idx]) {
			if (!strcmp(name, strtab + symtab[idx].st_name)) {
				return ELF_ST_BIND(symtab[idx].st_info);
			}
		}
	}

	return -1;
}

/**
* Load Indirect functions
*/
int load_indirect_functions(lua_State * L)
{
	/* Zero-initialised: __libc_ifunc_impl_list() can return a count larger
	 * than the number of slots it actually fills (observed on LoongArch
	 * glibc), so unwritten slots must read back as {NULL,...} to be skipped
	 * below rather than walked as uninitialised stack garbage. */
	struct libc_ifunc_impl entries[MAX_NUM_IMPL] = {0};
	size_t i = 0;
	int retv = 0;
	char *luacmd;

    for(const char** function_name = indirect_function_names; *function_name; function_name++) {
        size_t num_entries = __libc_ifunc_impl_list(*function_name, entries, MAX_NUM_IMPL);
	if (num_entries > MAX_NUM_IMPL) { num_entries = MAX_NUM_IMPL; }

	void *addr =  dlsym(NULL, *function_name);

	Dl_info info;
	Elf64_Sym *mydlsym = calloc(1, sizeof(Elf64_Sym));
#ifdef __GLIBC__
	if (dladdr1(addr, &info, (void **) &mydlsym, RTLD_DL_SYMENT)) {
		// Register the name with its real binding: the list holds both
		// standard names and their weak BSD aliases (memcmp/bcmp,
		// strchr/index, strrchr/rindex) resolving to the same address, and
		// public_symbol_from_addr() needs Global vs Weak to pick the
		// standard one.
		struct link_map *lm = 0;
		int bind = dladdr1(addr, &info, (void **) &lm, RTLD_DL_LINKMAP) ? dynsym_bind_by_name(lm, *function_name) : -1;
		char *hbind = symbol_tobind(bind >= 0 ? bind : STB_GLOBAL);
		retv = add_symbol(*function_name, info.dli_fname, "Function", hbind ? hbind : "Global", dlsym(NULL, *function_name)-info.dli_fbase, 8, dlsym(NULL, *function_name));
#else
	if (dladdr(addr, &info)) {
		retv = add_symbol(entries[i].name, info.dli_fname, "Function", "Global", (void*)((uintptr_t)entries[i].fn)-info.dli_fbase, 0, (void*)((uintptr_t)entries[i].fn));
#endif
	}else{
		retv = add_symbol(*function_name, "indirect:libc.so", "Function", "Global", dlsym(NULL, *function_name), 8, dlsym(NULL, *function_name));
	}

	luacmd = calloc(1, 2048);
	snprintf(luacmd, 2047, "function %s (a, b, c, d, e, f, g, h) j,k = libcall(%p, a, b, c, d, e, f, g, h); return j, k; end\n", *function_name, dlsym(NULL, *function_name));
	luabuff_append(luacmd);
	exec_luabuff();
	free(luacmd);

        for(i = 0; i < num_entries; i++) {
		/* __libc_ifunc_impl_list() can report an implementation with a NULL
		 * name (seen on LoongArch glibc): a nameless entry cannot be
		 * registered as a Lua function anyway, and strdup(NULL) faults in
		 * add_symbol(). Skip it. */
		if (!entries[i].name) { continue; }
#ifdef __GLIBC__
		if (dladdr1((void*)((uintptr_t)entries[i].fn), &info, (void **) &mydlsym, RTLD_DL_SYMENT)) {
			retv = add_symbol(entries[i].name, info.dli_fname, "Function", "Global", (void*)((uintptr_t)entries[i].fn)-info.dli_fbase, 8, (void*)((uintptr_t)entries[i].fn));
		}else{
			retv = add_symbol(entries[i].name, "indirect:libc.so", "Function", "Global", (void*)((uintptr_t)entries[i].fn), 8, (void*)((uintptr_t)entries[i].fn));
		}
#else
		if (dladdr((void*)((uintptr_t)entries[i].fn), &info)) {
			retv = add_symbol(entries[i].name, info.dli_fname, "Function", "Global", (void*)((uintptr_t)entries[i].fn)-info.dli_fbase, 0, (void*)((uintptr_t)entries[i].fn));
		}else{
			retv = add_symbol(entries[i].name, "indirect:libc.so", "Function", "Global", (void*)((uintptr_t)entries[i].fn), 0, (void*)((uintptr_t)entries[i].fn));
		}
#endif

		luacmd = calloc(1, 2048);
		snprintf(luacmd, 2047, "function %s (a, b, c, d, e, f, g, h) j,k = libcall(%p, a, b, c, d, e, f, g, h); return j, k; end\n", entries[i].name, (void*)((uintptr_t)entries[i].fn));
		luabuff_append(luacmd);
		exec_luabuff();
		free(luacmd);
        }
    }

	return 0;
	return retv;
}

/**
* Display Indirect functions
*/
int print_indirect_functions(lua_State * L)
{
    struct libc_ifunc_impl entries[MAX_NUM_IMPL] = {0};

    for(const char** function_name = indirect_function_names; *function_name; function_name++) {
        size_t num_entries = __libc_ifunc_impl_list(*function_name, entries, MAX_NUM_IMPL);
	if (num_entries > MAX_NUM_IMPL) { num_entries = MAX_NUM_IMPL; }

	void *addr =  dlsym(NULL, *function_name);

	Dl_info info;
	if (dladdr(addr, &info)) {
		printf("%p %s %s %p %lx\n", addr, *function_name,info.dli_fname, info.dli_fbase, addr - info.dli_fbase);
	}
        for(size_t i = 0; i < num_entries; i++) {
		addr =  dlsym(NULL, *function_name);
		if (dladdr(addr, &info)) {
			printf("  %p %s %s %p %lx\n", addr, entries[i].name,info.dli_fname, info.dli_fbase, addr - info.dli_fbase);
		}
        }
    }

    return 0;
}

#else
int load_indirect_functions(lua_State * L) {
  if (wsh->opt_verbose) {
    printf("WARNING: Indirect functions not supported on this libc\n");
  }
  return 0;
}

int print_indirect_functions(lua_State * L) {
  return 0;
}
#endif


/**
* Display symbols
*/
int print_symbols(lua_State * L)
{
	unsigned int scount = 0;
	symbols_t *s = 0, *stmp = 0;
	unsigned int i = 0;
	unsigned int pcnt = 0;
	char *symname = 0;
	char *libname = 0;
	unsigned int returnall = 0;
	unsigned int paginate = 0;

	read_arg1(symname);
	read_arg2(libname);
	read_arg3(returnall);

	paginate = wsh->opt_pagination;

	// Auto-detect if we should paginate
	// Only paginate if stdout is a terminal AND stdin is a terminal
	if (!isatty(STDOUT_FILENO) || !isatty(STDIN_FILENO)) {
		paginate = 0;
	}

	DL_COUNT(wsh->symbols, s, scount);

	if(returnall < 2){
		printf(" -- Total: %u symbols\n", scount);	
		printf(" -- Symbols:\n\n");
	        printf("    Type       Size                     Path                  Address              Name           (Demangled)\n");
		printf("-----------------------------------------------------------------------------------------------------------------\n");
	}

	/* create result table */
	lua_newtable(L);

	DL_FOREACH_SAFE(wsh->symbols, s, stmp) {
		if((!symname)||(strstr(s->symbol, symname))){
			if((!libname)||(strstr(s->libname, libname))){

				if(returnall < 2){
					printf("%s ", s->libname);
					for (i = strlen(s->libname); i < 40; i++)
						printf(" ");
					printf("%s ", s->symbol);
					for (i = strlen(s->symbol); i < 30; i++)
						printf(" ");
					printf("%s ", s->htype);
					for (i = strlen(s->htype); i < 10; i++)
						printf(" ");
					printf(" %s	%lx	\t\t%lu	%lx\n", s->hbind, s->value, s->size, s->addr);
				}

				/* Add symbol to Lua table */
				lua_pushstring(L, s->symbol);		/* push key */
				lua_getglobal(L, s->symbol);		/* get pointer to global with this name : keep it as value on top of stack */
			        lua_settable(L, -3);


					/* Handle pagination with smart detection */
					pcnt++;
					if (paginate && pcnt == LINES_MAX) {
						pcnt = 0;

						printf("\n-- More -- (%u functions displayed, 'a' for all, 'q' to quit, any key to continue)\n", scount);

						int c = getchar();

						// Handle EOF
						if (c == EOF) {
							break;
						}

						switch (c) {
						case 0x61:	// 'a'
						case 0x41:	// 'A'
							paginate = 0;	// Show all remaining
							break;
						case 0x71:	// 'q'
						case 0x51:	// 'Q'
							printf("\n");
							goto cleanup;
						default:
							break;
						}

						// Clear remaining input
						while ((c = getchar()) != '\n' && c != EOF);
					}


			}
		}
	}

cleanup:

	if(returnall < 2){
		printf("\n");
		printf(" -- %u symbols matched\n", pcnt);	
	}

	// Return scount as second return value
	lua_pushinteger(L, scount);

	return 2;	// Return 1 table + number of match
}

/**
* Display functions
*/
int print_functions(lua_State * L)
{
	unsigned int scount = 0;
	symbols_t *s = 0, *stmp = 0;
	unsigned int i = 0;
	unsigned int pcnt = 0;
	char *libname = 0;
	char *symname = 0;
	unsigned int returnall = 0;
	unsigned int paginate = 0;

	read_arg1(symname);
	read_arg2(libname);
	read_arg3(returnall);

	paginate = wsh->opt_pagination;

	// Auto-detect if we should paginate
	// Only paginate if stdout is a terminal AND stdin is a terminal
	if (!isatty(STDOUT_FILENO) || !isatty(STDIN_FILENO)) {
		paginate = 0;
	}

	DL_COUNT(wsh->symbols, s, scount);

	if(returnall < 2){
		printf(" -- Total: %u symbols\n", scount);	
		printf(" -- Functions:\n");
		printf("-----------------------------------------------------------------------------------------------------------------\n");
	}

	scount = 0;

	/* create result table */
	lua_newtable(L);

	DL_FOREACH_SAFE(wsh->symbols, s, stmp) {
		if (!strncmp(s->htype, "Function", 8)) {
			if ((!symname) || (strstr(s->symbol, symname))) {
				if ((!libname) || (strstr(s->libname, libname))) {
					scount++;

					if (returnall < 2) {
						printf("%s ", strlen(s->libname) ? s->libname : wsh->selflib);
						for (i = strlen(s->libname); i < 40; i++)
							printf(" ");
						printf("%s ", s->symbol);
						for (i = strlen(s->symbol); i < 30; i++)
							printf(" ");
						printf("%s ", s->htype);
						for (i = strlen(s->htype); i < 10; i++)
							printf(" ");
						printf(" %s\t%lx\t\t%lu\t%lx\n", s->hbind, s->value, s->size, s->addr);
					}

					/* Add function to Lua table */
					lua_pushstring(L, s->symbol);	/* push key */
					lua_getglobal(L, s->symbol);	/* get pointer to global with this name */
					lua_settable(L, -3);

					/* Handle pagination with smart detection */
					pcnt++;
					if (paginate && pcnt == LINES_MAX) {
						pcnt = 0;

						printf("\n-- More -- (%u functions displayed, 'a' for all, 'q' to quit, any key to continue)\n", scount);

						int c = getchar();

						// Handle EOF
						if (c == EOF) {
							break;
						}

						switch (c) {
						case 0x61:	// 'a'
						case 0x41:	// 'A'
							paginate = 0;	// Show all remaining
							break;
						case 0x71:	// 'q'
						case 0x51:	// 'Q'
							printf("\n");
							goto cleanup;
						default:
							break;
						}

						// Clear remaining input
						while ((c = getchar()) != '\n' && c != EOF);
					}
				}
			}
		}
	}

cleanup:
	if (returnall < 2) {
		printf("\n");
		printf(" -- %u functions matched\n", scount);
	}
	// Return scount as second return value
	lua_pushinteger(L, scount);
	return 2;		// Return 1 table + number of match
}

/**
* Display objects (typically globals)
*/
int print_objects(lua_State *L)
{
	unsigned int scount = 0;
	symbols_t *s = 0, *stmp = 0;
	unsigned int i = 0;
	unsigned int pcnt = 0;
	char *libname = 0;
	unsigned int paginate = 0;

	read_arg1(libname);

	paginate = wsh->opt_pagination;

	// Auto-detect if we should paginate
	// Only paginate if stdout is a terminal AND stdin is a terminal
	if (!isatty(STDOUT_FILENO) || !isatty(STDIN_FILENO)) {
		paginate = 0;
	}

	// Check for explicit pagination control in environment
	char *no_pager = getenv("WSH_NO_PAGER");
	if (no_pager && strcmp(no_pager, "1") == 0) {
		paginate = 0;
	}

	DL_COUNT(wsh->symbols, s, scount);
	printf(" -- Total: %u symbols\n", scount);

	scount = 0;
	printf(" -- Objects:\n\n");
	printf("    Type       Size                     Path                  Address              Name           (Demangled)\n");
	printf("-----------------------------------------------------------------------------------------------------------------\n");

	DL_FOREACH_SAFE(wsh->symbols, s, stmp) {
		if ((!libname) || (strstr(s->libname, libname))) {
			if (!strncmp(s->htype, "Object", 6)) {
				char *sname = strlen(s->libname) ? s->libname : wsh->selflib;
				scount++;

				// Print the object info
				printf("%s ", sname);
				for (i = strlen(sname); i < 40; i++)
					printf(" ");
				printf("%s ", s->symbol);
				for (i = strlen(s->symbol); i < 30; i++)
					printf(" ");
				printf("%s ", s->htype);
				for (i = strlen(s->htype); i < 10; i++)
					printf(" ");
				printf(" %s\t%lx\t\t%lu\t%lx\n", s->hbind, s->value, s->size, s->addr);

				pcnt++;

				// Handle pagination
				if (paginate && pcnt == LINES_MAX) {
					pcnt = 0;

					// Show pagination prompt
					printf("\n-- More -- (%u objects displayed, press 'a' for all, 'q' to quit, or any key to continue)\n", scount);

					int c = getchar();

					// Handle EOF or error
					if (c == EOF) {
						break;
					}

					switch (c) {
					case 0x61:	// 'a' - show all
					case 0x41:	// 'A' - show all
						paginate = 0;	// Disable pagination
						break;
					case 0x71:	// 'q' - quit
					case 0x51:	// 'Q' - quit
						printf("\n");
						goto cleanup;
					default:
						// Continue showing next page
						break;
					}

					// Clear any remaining input (like newline)
					while ((c = getchar()) != '\n' && c != EOF);
				}
			}
		}
	}

cleanup:
	printf("\n");
	printf(" -- %u objects matched\n", scount);
	return 0;
}

/**
* Display mapped librairies, return a list of library names
*/
int print_libs(lua_State * L)
{
	char *lastlib = "none";
	sections_t *s = 0, *stmp = 0;
	unsigned int scount = 0;

	/* create result table */
	lua_newtable(L);

	DL_FOREACH_SAFE(wsh->phdrs, s, stmp) {
			if(strncmp(lastlib,s->libname,strlen(lastlib))){
				scount++;
				printf("%s\n",s->libname);

				/* Add function to Lua table */
				lua_pushnumber(L, scount);		/* push key */
			        lua_pushstring(L, s->libname);		/* push value */
			        lua_settable(L, -3);
			}
			lastlib = s->libname;
	}

	/**
	* Define vdso
	*/
	printf("%s\n", EXTRA_VDSO);
	scount++;
	// Add function to Lua table //
	lua_pushnumber(L, scount);
	lua_pushstring(L, EXTRA_VDSO);
	lua_settable(L, -3);

	/* add self and vdso as shared library */
	if(wsh->opt_appear){
		// self
		scount++;
		printf("%s\n",wsh->selflib);

		// Add function to Lua table
		lua_pushnumber(L, scount);
	        lua_pushstring(L, wsh->selflib);
	        lua_settable(L, -3);

	}

	printf("\n");
	printf(" -- Total: %u libraries\n", scount);	

	// Return scount as second return value
	lua_pushinteger(L, scount);

	return 2;	// Return 1 table + number of matches
}

/**
* Display ELF sections
*/
int print_shdrs(void)
{
	char *lastlib = "";
	sections_t *s = 0, *stmp = 0;
	unsigned int scount = 0;
	char *segmenttype = "";
	char *segmentperms = "";
	segments_t *seg = 0;

	DL_COUNT(wsh->shdrs, s, scount);

	printf(" -- Total: %u sections\n", scount);	

	DL_FOREACH_SAFE(wsh->shdrs, s, stmp) {
			if(strncmp(lastlib,s->libname,strlen(lastlib))){
				printf("\n");
			}
			lastlib = s->libname;
			char *pcolor = DARKGRAY;	// NORMAL
			switch(s->flags&0x0f){
			case 2:	// r--
				pcolor = GREEN;
				break;
			case 3:	// rw-
				pcolor = BLUE;
				break;
			case 6:	// r-x
				pcolor = RED;
				break;
			case 7:	// rwx
			case 8:	// rwx
			case 9:	// rwx
				pcolor = MAGENTA;
				break;
			default:
				break;
			}

			segmenttype = "";
			segmentperms = "";
			seg = 0;

			seg = segment_from_addr(s->addr);
			if(seg){
				segmenttype = seg->type;
				segmentperms = seg->perms;
			}

			if(wsh->opt_hollywood){
				printf(NORMAL "%012lx-%012lx%s\t%s\t%lu\t%s\t%25s\t%s\t%s" NORMAL "\n", s->addr, s->addr + s->size, pcolor, s->perms, s->size, s->libname, s->name, segmenttype, segmentperms);
			}else{
				printf("%012lx-%012lx\t%s\t%lu\t%s\t%25s\t%s\t%s\n", s->addr, s->addr + s->size, s->perms, s->size, s->libname, s->name, segmenttype, segmentperms);
			}
	}

	printf("\n");
	printf(" -- Total: %u sections\n", scount);	

	return 0;
}

/**
* Display Entry points
*/
int print_eps(void)
{
	eps_t *s = 0, *stmp = 0;
	unsigned int scount = 0;

	DL_COUNT(wsh->eps, s, scount);

	printf(" -- Total: %u entry points\n\n", scount);	

	DL_FOREACH_SAFE(wsh->eps, s, stmp) {
		printf("%012llx\t%s\n", s->addr, s->name);
	}
	return 0;
}

/**
* Sort function helper for sections
*/
int shdr_cmp(sections_t *a, sections_t *b)
{
	return (a->addr - b->addr);
}

/**
* Sort function helper for segments
*/
int phdr_cmp(segments_t *a, segments_t *b)
{
	return (a->addr - b->addr);
}

/**
* Reload linked lists from ELFs binaries
*/
int reload_elfs(void)
{
	empty_eps();

	empty_phdrs();
	dl_iterate_phdr(phdr_callback, NULL);
	DL_SORT(wsh->phdrs, phdr_cmp);

	empty_shdrs();
	dl_iterate_phdr(shdr_callback, NULL);
	DL_SORT(wsh->shdrs, shdr_cmp);

	return 0;
}

/**
* Display section headers (ELF Sections)
*/
static int shdrs(lua_State * L)
{
	print_shdrs();
	return 0;
}


/**
* Display ELF Entry points
*/
int entrypoints(lua_State * L)
{
	print_eps();
	return 0;
}

/**
* Open a manual page
*/
int man(lua_State * L)
{
	void *arg = 0;
	char cmd[255];

	if (lua_isstring(L, 1)) {
		arg = luaL_checkstring(L, 1);
		memset(cmd, 0x00, 255);
		snprintf(cmd, 254, "man %s", (char*) arg);	// Obvious injection. We don't care
		system(cmd);
	}
	return 0;
}


/**
* Display information on an object/memory address
*/
int info(lua_State *L)
{
	void *symbol = 0;
	unsigned long long int ret = 0;
	Dl_info dli;
	char *error = 0;
	Elf_Sym *s = 0;
	unsigned int stype = 0, sbind = 0;
	char *htype = 0, *hbind = 0;
	unsigned long long int n = 0;
	const char *func_name = NULL;

	// Check argument type in order: string, function, userdata, number

	// Case 1: String (function name)
	if (lua_isstring(L, 1)) {
		symbol = luaL_checkstring(L, 1);

		// Existing string handling code...
		symbols_t *sym = symbol_from_name(symbol);
		if (!sym) {
			printf(" * Symbol %s does not exist\n", (char *) symbol);
			return 0;
		}
		ret = (unsigned long int) dlsym(wsh->mainhandle, symbol);
		if ((error = dlerror()) != NULL) {
			fprintf(stderr, "ERROR: %s\n", error);
			return 0;
		}
#ifdef __GLIBC__
		if (dladdr1(ret, &dli, (void **) &s, RTLD_DL_SYMENT) && (s)) {
			stype = ELF_ST_TYPE(s->st_info);
			htype = symbol_totype(stype);
			sbind = ELF_ST_BIND(s->st_info);
			hbind = symbol_tobind(sbind);
			char *secname = "";
			sections_t *sec = section_from_addr(dli.dli_saddr);
			if (sec) {
				secname = sec->name;
			}
			printf(" * %s %s %s at %p	%s:%s size:%lu\n", htype, hbind, dli.dli_sname, dli.dli_saddr, dli.dli_fname, secname, s->st_size);
#else
		if (dladdr(ret, &dli)) {
			stype = 2;
			htype = symbol_totype(stype);
			sbind = 1;
			hbind = symbol_tobind(sbind);
			char *secname = "";
			sections_t *sec = section_from_addr(dli.dli_saddr);
			if (sec) {
				secname = sec->name;
			}
			printf(" * %s %s %s at %p %s:%s size:%lu\n", htype, hbind, dli.dli_sname, dli.dli_saddr, dli.dli_fname, secname, 0);
#endif
		} else {
			printf(" * symbol %s does not exist.\n", (char *) symbol);
		}
		return 0;
	}
	// Case 2: Function object (try to extract name and look up)
	if (lua_isfunction(L, 1)) {
		// First, try direct C function
		lua_CFunction cfunc = lua_tocfunction(L, 1);

		if (cfunc) {
			// It's a C function - get its address directly
			n = (unsigned long long int) cfunc;
			printf(" * C function at address: 0x%llx\n", n);

			symbols_t *sym = symbol_from_addr(n);
			if (sym) {
				if (sym->addr == n) {
					printf(" * %s %s %s from %s\tsize:%lu\n", sym->hbind, sym->htype, sym->symbol, sym->libname, sym->size);
				} else {
					printf(" * %llu bytes within %s %s %s from %s\tsize:%lu\n", n - sym->addr, sym->hbind, sym->htype, sym->symbol, sym->libname, sym->size);
				}
			}

			sections_t *sec = section_from_addr(n);
			if (sec) {
				printf(" * %llu bytes within %s:%s  %s\n", n - sec->addr, sec->libname, sec->name, sec->perms);
			}
			return 0;
		}
		// It's a Lua function (wrapped by wsh)
		// Strategy: Search global namespace for this function reference
		// Then use the name to look up the symbol

		printf(" * Lua-wrapped function detected\n");

		// Push the function argument onto the stack again (it's at index 1)
		// Then iterate through _G to find its name
		lua_pushvalue(L, 1);	// Push function to top of stack

		// Get the global table
		lua_pushglobaltable(L);	// Now global table is on top

		// Iterate through globals to find this function
		lua_pushnil(L);	// First key
		while (lua_next(L, -2) != 0) {
			// Stack: ..., function, _G, key, value

			// Check if value equals our function (at index -4 now)
			if (lua_rawequal(L, -1, -4)) {
				// Found it! Get the key (name)
				if (lua_isstring(L, -2)) {
					func_name = lua_tostring(L, -2);
					printf(" * Found function name: %s\n", func_name);

					// Now look it up in symbol table
					symbols_t *sym = symbol_from_name(func_name);
					if (sym) {
						printf(" * %s %s %s from %s\tsize:%lu bytes\n", sym->hbind, sym->htype, sym->symbol, sym->libname, sym->size);

						// Show address if it looks valid
						if (sym->addr > 0x10000) {
							printf(" * at address: 0x%lx\n", sym->addr);

							sections_t *sec = section_from_addr(sym->addr);
							if (sec) {
								printf(" * within %s:%s  %s\n", sec->libname, sec->name, sec->perms);
							}
						} else if (sym->addr > 0) {
							printf(" * offset in file: 0x%lx\n", sym->addr);
						}
					} else {
						printf(" * Symbol not found in symbol table\n");
					}

					lua_pop(L, 2);	// Pop value and key
					break;
				}
			}

			lua_pop(L, 1);	// Pop value, keep key for next iteration
		}

		lua_pop(L, 2);	// Pop global table and function copy

		if (!func_name) {
			printf(" * Could not determine function name from globals\n");
			printf(" * Tip: Use info('function_name') instead\n");
		}

		return 0;
	}
	// Case 3: Userdata
	if (lua_islightuserdata(L, 1) || lua_isuserdata(L, 1)) {
		void *ptr = lua_touserdata(L, 1);
		n = (unsigned long long int) ptr;

		printf(" * userdata at address: 0x%llx\n", n);

		symbols_t *sym = symbol_from_addr(n);
		if (sym) {
			if (sym->addr == n) {
				printf(" * %s %s %s from %s\tsize:%lu\n", sym->hbind, sym->htype, sym->symbol, sym->libname, sym->size);
			} else {
				printf(" * %llu bytes within %s %s %s from %s\tsize:%lu\n", n - sym->addr, sym->hbind, sym->htype, sym->symbol, sym->libname, sym->size);
			}
		}

		return 0;
	}
	// Case 4: Number (address)
	if (lua_isnumber(L, 1)) {
		n = lua_tonumber(L, 1);

		if (msync((void *) (n & ~0xfff), 4096, 0) == 0) {
			printf(" * address 0x%llx is mapped\n", n);

			symbols_t *sym = symbol_from_addr(n);
			if (sym) {
				if (sym->addr == n) {
					printf(" * %s %s %s from %s\tsize:%lu\n", sym->hbind, sym->htype, sym->symbol, sym->libname, sym->size);
				} else {
					printf(" * %llu bytes within %s %s %s from %s\tsize:%lu\n", n - sym->addr, sym->hbind, sym->htype, sym->symbol, sym->libname, sym->size);
				}
			}

			sections_t *sec = section_from_addr(n);
			if (sec) {
				printf(" * %llu bytes within %s:%s  %s\n", n - sec->addr, sec->libname, sec->name, sec->perms);
			}

			sections_t *seg = segment_from_addr(n);
			if (seg) {
				printf(" * %llu bytes within %s:%s  %s\n", n - seg->addr, seg->libname, seg->name, seg->perms);
			}
		} else {
			printf(" * address 0x%llx is not mapped\n", n);
		}

		return 0;
	}
	// Case 5: Unsupported type
	printf("ERROR: info() requires a string (function name), number (address), or function object\n");
	printf("       Usage: info('function_name') or info(function) or info(0xaddress)\n");
	printf("       Got type: %s\n", lua_typename(L, lua_type(L, 1)));

	return 0;
}

/**
* Buffer management subroutines
*/

// allocate a char **
int alloccharbuf(lua_State * L)
{
	int n = 0;
	char *ptr = 0;

	n = lua_tonumber(L, 1);
	ptr = calloc(n * sizeof(char *), 1);
	lua_pushnumber(L, (unsigned long int) ptr);
	return 1;
}

// set a pointer within the char **
int setcharbuf(lua_State * L)
{
	char **buff = 0;
	unsigned int pos = 0;
	char *val = 0;

	buff = (unsigned long int) lua_tonumber(L, 1);
	pos = lua_tonumber(L, 2);
	val = lua_tostring(L, 3);

	buff[pos] = val;
	return 0;
}

/**
* Read a string (to a LUA string)
*/
int rdstr(lua_State * L)
{
	char *buff = 0;
	unsigned int n = 0;
	char *val = 0;

	buff = (unsigned long int) lua_tonumber(L, 1);
	n = lua_tonumber(L, 2);
	val = buff;
	if(n){
		lua_pushlstring(L, val, n);	// Push string with length specifier
	}else{
		lua_pushstring(L, val);	// Ascii : push string (no length)
	}
	return 1;
}

/**
* Read a number (to a LUA number)
*/
int rdnum(lua_State * L)
{
	int *buff = 0;
	int val = 0;

	buff = (int) lua_tonumber(L, 1);
	val = buff[0];

	lua_pushnumber(L, (int) val);

	return 1;
}

// read a pointer within the char **
int getcharbuf(lua_State * L)
{
	char **buff = 0;
	unsigned int pos = 0;
	char *val = 0;

	buff = (unsigned long int) lua_tonumber(L, 1);
	pos = lua_tonumber(L, 2);

	val = buff[pos];
	lua_pushstring(L, val);	// Ascii : push string
	return 1;
}


/**
*
* Enable multi-line paste into WSH
*
*/

/**
* Check if syntax error is due to incomplete statement
*/
static int incomplete(lua_State *L, int status)
{
	if (status == LUA_ERRSYNTAX) {
		size_t lmsg;
		const char *msg = lua_tolstring(L, -1, &lmsg);
		if (strstr(msg, "<eof>") != NULL) {
			lua_pop(L, 1);
			return 1;
		}
	}
	return 0;
}

/**
 * Main function to run a WSH shell
 */
int run_shell(lua_State *L)
{
	if (!isatty(STDIN_FILENO)) {
		/* Non-interactive mode with multiline support */
		char *input_buffer = NULL;
		size_t buffer_size = 0;
		size_t buffer_len = 0;
		char line[4096];	/* Temp buffer for fgets */

		for (;;) {
			if (fgets(line, sizeof(line), stdin) == NULL) {
				/* EOF: try to process any remaining buffer */
				if (buffer_len > 0) {
					int status = luaL_loadbuffer(L, input_buffer, buffer_len, "=(shell)");
					if (status == LUA_OK) {
						/* Execute */
						status = lua_pcall(L, 0, LUA_MULTRET, 0);
						if (status == LUA_OK) {
							/* Print any return values */
							int n = lua_gettop(L);
							if (n > 0) {
								luaL_checkstack(L, LUA_MINSTACK, "too many results to print");
								lua_getglobal(L, "print");
								lua_insert(L, 1);
								if (lua_pcall(L, n, 0, 0) != LUA_OK) {
									fprintf(stderr, "error calling 'print' (%s)\n", lua_tostring(L, -1));
									lua_pop(L, 1);
								}
							}
						} else {
							fprintf(stderr, "ERROR: %s\n", lua_tostring(L, -1));
							lua_pop(L, 1);
						}
						lua_settop(L, 0);
					} else {
						/* Treat incomplete or syntax error at EOF as error */
						fprintf(stderr, "ERROR: %s\n", lua_tostring(L, -1));
						lua_pop(L, 1);
						lua_settop(L, 0);
					}
					buffer_len = 0;
				}
				free(input_buffer);
				return 0;
			}

			/* Trim trailing newline if present */
			size_t line_len = strlen(line);
			if (line_len > 0 && line[line_len - 1] == '\n') {
				line[--line_len] = '\0';
			}

			/* Check for special "cont" to exit */
			if (strcmp(line, "cont") == 0) {
				free(input_buffer);
				return 0;
			}

			/* Allocate or expand buffer */
			size_t needed = buffer_len + line_len + 2;	/* +1 for \n if needed, +1 for \0 */
			if (needed > buffer_size) {
				buffer_size = needed + 1024;
				input_buffer = realloc(input_buffer, buffer_size);
				if (input_buffer == NULL) {
					fprintf(stderr, "Out of memory\n");
					free(input_buffer);
					return 0;
				}
			}

			/* Append line to buffer */
			if (buffer_len > 0) {
				input_buffer[buffer_len++] = '\n';
			}
			memcpy(input_buffer + buffer_len, line, line_len);
			buffer_len += line_len;
			input_buffer[buffer_len] = '\0';

			/* Try to compile */
			int status = luaL_loadbuffer(L, input_buffer, buffer_len, "=(shell)");
			if (status == LUA_OK) {
				/* Success - execute it */
				status = lua_pcall(L, 0, LUA_MULTRET, 0);
				if (status == LUA_OK) {
					/* Print any return values */
					int n = lua_gettop(L);
					if (n > 0) {
						luaL_checkstack(L, LUA_MINSTACK, "too many results to print");
						lua_getglobal(L, "print");
						lua_insert(L, 1);
						if (lua_pcall(L, n, 0, 0) != LUA_OK) {
							fprintf(stderr, "error calling 'print' (%s)\n", lua_tostring(L, -1));
							lua_pop(L, 1);
						}
					}
				} else {
					fprintf(stderr, "ERROR: %s\n", lua_tostring(L, -1));
					lua_pop(L, 1);
				}
				/* Clear buffer for next input */
				buffer_len = 0;
				lua_settop(L, 0);
			} else if (incomplete(L, status)) {
				/* Incomplete input - continue reading */
				continue;
			} else {
				/* Real syntax error */
				fprintf(stderr, "ERROR: %s\n", lua_tostring(L, -1));
				lua_pop(L, 1);
				/* Clear buffer and start over */
				buffer_len = 0;
				lua_settop(L, 0);
			}
		}
	} else {
		/* Interactive mode with multiline support */
		/* Set up history and completion */
		char *SHELL_HISTORY = calloc(1024, 1);
		snprintf(SHELL_HISTORY, 1023, "%s/%s", getenv("HOME"), SHELL_HISTORY_NAME);
		linenoiseHistoryLoad(SHELL_HISTORY);
		linenoiseSetCompletionCallback(completion);
		linenoiseSetMultiLine(1);	/* Enable multiline support */
		lua_settop(L, 0);	// Ignore previous errors in Lua
		/* Buffer for accumulating multiline input */
		char *input_buffer = NULL;
		size_t buffer_size = 0;
		size_t buffer_len = 0;
		while (1) {
			const char *prompt = (buffer_len > 0) ? ">> " : "> ";
			char *line = linenoise(prompt);
			if (line == NULL)
				break;	/* EOF (Ctrl+D) */
			/* Allocate or expand buffer */
			size_t line_len = strlen(line);
			size_t needed = buffer_len + line_len + 2;	/* +1 for \n, +1 for \0 */
			if (needed > buffer_size) {
				buffer_size = needed + 1024;	/* extra space */
				input_buffer = realloc(input_buffer, buffer_size);
				if (input_buffer == NULL) {
					fprintf(stderr, "Out of memory\n");
					free(line);
					break;
				}
			}
			/* Add line to buffer */
			if (buffer_len == 0) {
				strcpy(input_buffer, line);
				buffer_len = line_len;
			} else {
				input_buffer[buffer_len] = '\n';
				strcpy(input_buffer + buffer_len + 1, line);
				buffer_len += line_len + 1;
			}
			free(line);
			/* Try to compile the accumulated input */
			int status = luaL_loadbuffer(L, input_buffer, buffer_len, "=stdin");
			if (status == LUA_OK) {
				/* Success - execute it */
				if (buffer_len > 0) {
					linenoiseHistoryAdd(input_buffer);
				}
				status = lua_pcall(L, 0, LUA_MULTRET, 0);
				if (status == LUA_OK) {
					/* Print any return values */
					int n = lua_gettop(L);
					if (n > 0) {
						luaL_checkstack(L, LUA_MINSTACK, "too many results to print");
						lua_getglobal(L, "print");
						lua_insert(L, 1);
						if (lua_pcall(L, n, 0, 0) != LUA_OK) {
							fprintf(stderr, "error calling 'print' (%s)\n", lua_tostring(L, -1));
							lua_pop(L, 1);
						}
					}
				} else {
					fprintf(stderr, "ERROR: %s\n", lua_tostring(L, -1));
					lua_pop(L, 1);
				}
				/* Clear buffer for next input */
				buffer_len = 0;
				lua_settop(L, 0);
			} else if (incomplete(L, status)) {
				/* Incomplete input - continue reading */
				continue;
			} else {
				/* Real syntax error */
				fprintf(stderr, "ERROR: %s\n", lua_tostring(L, -1));
				lua_pop(L, 1);
				/* Clear buffer and start over */
				buffer_len = 0;
				lua_settop(L, 0);
			}
			linenoiseHistorySave(SHELL_HISTORY);
		}
		/* Cleanup */
		if (input_buffer) {
			free(input_buffer);
		}
		linenoiseHistorySave(SHELL_HISTORY);
		free(SHELL_HISTORY);
	}
	return 0;
}

/**
* Learn function prototypes
*/
int learn_proto(unsigned long*arg, unsigned long int faultaddr, int reason)
{
	char *tag = 0;
	long int offset = 0;
	unsigned int i = 0;
	unsigned int argn = 0;
	symbols_t *s = 0;

	if(!reason) { return 0; }		// No error
	if(!faultaddr) { return 0; }		// No Address
	if(faultaddr < 0x1000) { return 0; }	// Address in first page
	if(faultaddr > 0xf000000000000000) { return 0; }	// Address out of userland
	switch(reason){
	case 1:	// read
		tag = "_input_ptr";
		break;
	case 2: // write
		tag = "_output_ptr";
		break;
	case 4: // Exec
		tag = "_exec_ptr";
		break;
	default:
		return 0;
	}

	for(i=1; i<=7; i++){
		if((faultaddr & ~0xfff) == (arg[i] & ~0xfff)){ argn = i; }
	}

#if defined(__s390x__)
	/*
	* s390x: glibc's large-copy paths can report the fault one page past
	* the operand's first page. Accept that only if a single argument fits.
	*/
	if(!argn){
		for(i=1; i<=7; i++){
			if((faultaddr & ~0xfff) == ((arg[i] & ~0xfff) + 0x1000)){
				if(argn){ argn = 0; break; }	// ambiguous: give up
				argn = i;
			}
		}
	}
#endif

	if(!argn){ return 0; }	// Can't match fault address with any argument

	for(i=1; i<=7; i++){
		if((arg[i] == arg[argn])&&(argn != i)){ return 0; }	// 2 arguments in same page, can't conclude
	}

	offset = faultaddr - arg[argn];

	if(arg[argn] == 0xffff){ return 0; }
	if(arg[argn] == 0x7fff){ return 0; }
	if(arg[argn] == 0xffffffff){ return 0; }
	if(arg[argn] == 0x7fffffff){ return 0; }

	s = public_symbol_from_addr(arg[0]);
	if (!s) { s = symbol_from_addr(arg[0]); }
	if (!s) { s = ifunc_symbol_from_resolved_addr(arg[0]); } /* glibc IFUNC: resolved variant has no public symbol */
	if (!s) { return 0; }

	if(!wsh->learnfile){
		const char *path = wsh->learnlog
			? wsh->learnlog : DEFAULT_LEARN_FILE;

		wsh->learnfile = fopen(path, "a+");

		if(!wsh->learnfile){
			perror(path);
			return 0;
		}
	}

	fprintf(wsh->learnfile, "TAG %s %s argument%u %s %ld\n", s->libname, s->symbol, argn, tag, offset);
	fflush(wsh->learnfile);

	return 0;
}

int sort_learnt(learn_t *a, learn_t *b)
{
	return memcmp(&a->key, &b->key, sizeof(learn_key_t));
}

/**
* Display learned prototypes
*/
int prototypes(lua_State * L)
{
	char *pattern = 0;
	char *patternlib = 0;
	char *patterntag = 0;
	char line[1024];
	learn_t *l = 0, *p = 0;

	read_arg1(pattern);
	read_arg2(patternlib);
	read_arg3(patterntag);

	if(!wsh->learnfile){
		const char *path = wsh->learnlog
			? wsh->learnlog : DEFAULT_LEARN_FILE;

		wsh->learnfile = fopen(path, "a+");

		if(!wsh->learnfile){
			perror(path);
			return 0;
		}
	}

	fseek(wsh->learnfile, 0, SEEK_SET);

	/**
	* Read all the lines to learnt data structure
	*/
	while (fgets(line, sizeof(line), wsh->learnfile)) {
		l = (learn_t*) calloc(1,sizeof(learn_t));

		sscanf(line, "%10s %200s %200s %20s %200s %20s", l->key.ttype, l->key.tlib, l->key.tfunction, l->key.targ, l->key.tvalue, l->toffset);

		// make sure tag type is correct, else discard
		if(strncmp(l->key.ttype, "TAG", 3)){
			if(strncmp(l->key.ttype, "SIG", 3)){	// SIG lines are expected: skip silently
				printf("WARNING: Unknown TAG type: %s\n", l->key.ttype);
			}
			free(l);
			continue;
		}

		// add to linked list if not present, else free
		HASH_FIND(hh, protorecords, &l->key, sizeof(learn_key_t), p);
		if(p){
			free(l);
		}else{
			HASH_ADD(hh, protorecords, key, sizeof(learn_key_t), l);
		}
	}

	/**
	* Sort learnt data structures
	*/
	HASH_SRT(hh, protorecords, sort_learnt);

	printf("\n [*] Prototypes: (from %u tag information)\n", HASH_COUNT(protorecords));
	HASH_ITER(hh, protorecords, l, p) {
		if((!patternlib) || (strstr(l->key.tlib, patternlib))){
			if((!pattern) || (!strncmp(pattern, l->key.tfunction, strlen(pattern)))){
				if((!patterntag) || (strstr(l->key.tvalue, patterntag))){
					printf("%s\t%s\t%s\t%s\t%s\n", l->key.tlib, l->key.tfunction, l->key.targ, l->key.tvalue, l->toffset);
				}
			}
		}
	}
	return 0;
}

/**
* Emit learned prototypes as a C header, annotated with Microsoft SAL.
*
* Same learned TAG records as prototypes(), but grouped per function and
* rendered as compilable declarations. The learned behaviour maps to SAL:
*   _input_ptr  (read)  -> _In_     const void *
*   _output_ptr (write) -> _Out_          void *
*   both                -> _Inout_        void *
*   _exec_ptr   (exec)  -> _Exec_         void (*)()   (custom; no SAL dir)
*   (no tag seen)       ->                long         (scalar / unknown)
*
* Caveats: these are BEHAVIOURAL types, not true C types (void*, never the
* element type); the argument count is a lower bound (highest index ever
* observed faulting); and a pointer never dereferenced in a traced call is
* indistinguishable from a scalar. Optional args mirror prototypes():
*   prototypes_c()                 -- all learned functions
*   prototypes_c("fun")            -- only functions matching this prefix
*   prototypes_c("fun","libname")  -- ... in libraries matching this
*/
#define PROTO_MAXARG 8
#define PROTO_IN   1
#define PROTO_OUT  2
#define PROTO_EXEC 4

/**
* Gather the learned per-argument tag bitmask for one (lib,function) from the
* protorecords hash. Returns 1 if any learned argument data was found, with
* argtag[1..maxarg] filled and *maxarg set to the highest index observed.
*/
static int proto_gather_args(const char *lib, const char *func,
			     unsigned int *argtag, unsigned int *maxarg)
{
	learn_t *g = 0, *gt = 0;
	unsigned int i = 0;
	int found = 0;

	for(i = 0; i <= PROTO_MAXARG; i++){ argtag[i] = 0; }
	*maxarg = 0;

	HASH_ITER(hh, protorecords, g, gt) {
		unsigned int n = 0;
		if(strcmp(g->key.tlib, lib) || strcmp(g->key.tfunction, func)) { continue; }
		if(sscanf(g->key.targ, "argument%u", &n) != 1) { continue; }
		if(n < 1 || n > PROTO_MAXARG) { continue; }
		if(n > *maxarg) { *maxarg = n; }
		if(strstr(g->key.tvalue, "_input_ptr"))  { argtag[n] |= PROTO_IN;   }
		if(strstr(g->key.tvalue, "_output_ptr")) { argtag[n] |= PROTO_OUT;  }
		if(strstr(g->key.tvalue, "_exec_ptr"))   { argtag[n] |= PROTO_EXEC; }
		found = 1;
	}
	return found;
}

/**
* Emit one function declaration. When learned argument data exists the
* parameters carry SAL annotations; otherwise the arg list is left
* unspecified -- "void *f();" -- exactly as headers() would print it.
*/
static void proto_emit_func(const char *lib, const char *func)
{
	unsigned int argtag[PROTO_MAXARG + 1];
	unsigned int maxarg = 0, i = 0;
	int found = proto_gather_args(lib, func, argtag, &maxarg);

	printf("/* %s */\n", lib ? lib : "?");
	printf("void *%s(", func);
	if(!found || maxarg == 0){
		// No behaviour learned: arity/types unknown (K&R unspecified args)
		printf(");\n");
		return;
	}
	for(i = 1; i <= maxarg; i++){
		unsigned int t = argtag[i];
		if(i > 1){ printf(", "); }
		if(t & PROTO_EXEC){
			printf("_Exec_ void (*argument%u)()", i);
		}else if((t & PROTO_IN) && (t & PROTO_OUT)){
			printf("_Inout_ void *argument%u", i);
		}else if(t & PROTO_OUT){
			printf("_Out_ void *argument%u", i);
		}else if(t & PROTO_IN){
			printf("_In_ const void *argument%u", i);
		}else{
			printf("long argument%u", i);
		}
	}
	printf(");\n");
}

/**
* Is (lib,function) present in the symbol table as a Function symbol?
*/
static int proto_func_in_symbols(const char *lib, const char *func)
{
	symbols_t *s = 0, *stmp = 0;
	DL_FOREACH_SAFE(wsh->symbols, s, stmp) {
		if(!s->htype || strncmp(s->htype, "Function", 8)) { continue; }
		if(!s->symbol || strcmp(s->symbol, func)) { continue; }
		if(lib && (!s->libname || strcmp(s->libname, lib))) { continue; }
		return 1;
	}
	return 0;
}

/**
* Emit a C header for the loaded program(s): a superset of headers() enriched
* with learned argument behaviour. This subsumes headers(): it declares every
* imported data object as an extern, and every imported function as a
* prototype -- SAL-annotated (_In_/_Out_/_Inout_/_Exec_) where libcall()
* tracing has learned how an argument is used, or with an unspecified argument
* list otherwise. Functions seen only in the learn log (e.g. indirect libc
* entries not in the symbol table) are appended too.
*
* Optional filters mirror prototypes()/headers():
*   prototypes_c()                 -- everything loaded
*   prototypes_c("fun")            -- only symbols whose name starts with this
*   prototypes_c("fun","libname")  -- ... in libraries matching this
*/
int prototypes_c(lua_State * L)
{
	char *pattern = 0;
	char *patternlib = 0;
	char line[1024];
	learn_t *l = 0, *p = 0;
	symbols_t *s = 0, *stmp = 0;

	read_arg1(pattern);
	read_arg2(patternlib);

	if(!wsh->learnfile){
		const char *path = wsh->learnlog
			? wsh->learnlog : DEFAULT_LEARN_FILE;

		wsh->learnfile = fopen(path, "a+");

		if(!wsh->learnfile){
			perror(path);
			return 0;
		}
	}
	fseek(wsh->learnfile, 0, SEEK_SET);

	// Load learnt records into the shared hash (dedup, same as prototypes())
	while (fgets(line, sizeof(line), wsh->learnfile)) {
		l = (learn_t*) calloc(1,sizeof(learn_t));
		sscanf(line, "%10s %200s %200s %20s %200s %20s", l->key.ttype, l->key.tlib, l->key.tfunction, l->key.targ, l->key.tvalue, l->toffset);
		if(strncmp(l->key.ttype, "TAG", 3)){
			free(l);
			continue;
		}
		HASH_FIND(hh, protorecords, &l->key, sizeof(learn_key_t), p);
		if(p){ free(l); } else { HASH_ADD(hh, protorecords, key, sizeof(learn_key_t), l); }
	}
	HASH_SRT(hh, protorecords, sort_learnt);

	// SAL preamble so the emitted header compiles anywhere (real sal.h, if
	// present, defines _In_/_Out_/_Inout_ already; _Exec_ is ours).
	printf("/**\n* Automatically generated by the Witchcraft Compiler Collection %s\n*\n", WVERSION);
	printf("* Prototypes inferred from observed argument behaviour (SAL-annotated).\n*/\n\n");
	printf("#ifndef _In_\n# define _In_\n# define _Out_\n# define _Inout_\n#endif\n");
	printf("#ifndef _Exec_\n# define _Exec_\n#endif\n\n");

	// 1) Imported data objects, as externs (same surface as headers())
	printf("/**\n* Imported objects\n**/\n");
	DL_FOREACH_SAFE(wsh->symbols, s, stmp) {
		if((patternlib && (!s->libname || !strstr(s->libname, patternlib)))) { continue; }
		if((pattern && (!s->symbol || strncmp(pattern, s->symbol, strlen(pattern))))) { continue; }
		if(!s->htype || strncmp(s->htype, "Object", 6)) { continue; }
		printf("extern void *%s;\t/* %s */\n", s->symbol, s->libname ? s->libname : "?");
	}

	// 2) Imported functions, enriched with learned argument behaviour
	printf("\n/**\n* Imported functions\n**/\n");
	DL_FOREACH_SAFE(wsh->symbols, s, stmp) {
		if((patternlib && (!s->libname || !strstr(s->libname, patternlib)))) { continue; }
		if((pattern && (!s->symbol || strncmp(pattern, s->symbol, strlen(pattern))))) { continue; }
		if(!s->htype || strncmp(s->htype, "Function", 8)) { continue; }
		if(s->symbol && !strncmp(s->symbol, "main", 5)) { continue; }	// headers() skips main
		proto_emit_func(s->libname, s->symbol);
	}

	// 3) Functions known only from the learn log (not in the symbol table),
	//    e.g. indirect libc entries. Emit each distinct one once.
	{
		learn_t *fiter = 0, *ftmp = 0, *giter = 0, *gtmp = 0;
		HASH_ITER(hh, protorecords, fiter, ftmp) {
			if(patternlib && !strstr(fiter->key.tlib, patternlib)) { continue; }
			if(pattern && strncmp(pattern, fiter->key.tfunction, strlen(pattern))) { continue; }
			if(proto_func_in_symbols(fiter->key.tlib, fiter->key.tfunction)) { continue; }

			// already emitted earlier in this pass?
			int seen = 0;
			HASH_ITER(hh, protorecords, giter, gtmp) {
				if(giter == fiter) { break; }
				if(!strcmp(giter->key.tlib, fiter->key.tlib) &&
				   !strcmp(giter->key.tfunction, fiter->key.tfunction)) { seen = 1; break; }
			}
			if(seen) { continue; }
			proto_emit_func(fiter->key.tlib, fiter->key.tfunction);
		}
	}

	return 0;
}

/**
* Invoke a raw system call by number, with up to 6 arguments.
*
* Usage from lua:
*   ret, err = lsyscall(nr [, a1, a2, a3, a4, a5, a6])
*
* Number arguments are passed by value; string/userdata arguments are passed
* as the address of their bytes (so a buffer allocated with balloc()/xalloc()
* or a Lua string can back a pointer argument). Returns two values: the raw
* syscall return (negative values are returned as-is, not folded into errno)
* and errno (0 on success).
*
* This is the syscall sibling of libcall(): where libcall() reaches userland
* functions, lsyscall() reaches the kernel ABI directly, so a regression
* suite can probe which syscalls survive the wsh call path.
*/
int lsyscall(lua_State * L)
{
	long int nr = 0;
	long int a[6] = { 0, 0, 0, 0, 0, 0 };
	long int ret = 0;
	int e = 0;
	int i = 0;

	nr = (long int) luaL_checkinteger(L, 1);

	for (i = 0; i < 6; i++) {
		int idx = i + 2;			// args start at lua stack slot 2
		if (lua_isnil(L, idx)) {
			a[i] = 0;
		} else if (lua_isnumber(L, idx)) {
			a[i] = (long int) lua_tointeger(L, idx);
		} else if (lua_isstring(L, idx)) {
			a[i] = (long int) lua_tostring(L, idx);
		} else if (lua_isuserdata(L, idx)) {
			a[i] = (long int) lua_touserdata(L, idx);
		} else {
			a[i] = 0;
		}
	}

	errno = 0;
#ifdef __OpenBSD__
	/* OpenBSD removed the libc syscall(2) wrapper (msyscall/pledge hardening);
	 * the raw-syscall binding is unavailable there. */
	ret = -1; errno = ENOSYS;
#else
	ret = syscall(nr, a[0], a[1], a[2], a[3], a[4], a[5]);
#endif
	e = errno;

	lua_pushinteger(L, ret);
	lua_pushinteger(L, e);
	return 2;
}

/**
* eflags_get() -> value
* Read the current RFLAGS.
*/
static int eflags_get(lua_State * L)
{
#if defined(__amd64__)
	unsigned long long fl = 0;
	asm volatile("pushfq; pop %0" : "=r"(fl));
	lua_pushinteger(L, (lua_Integer) fl);
	return 1;
#else
	(void)L; lua_pushnil(L); return 1;
#endif
}

/**
* eflags_set(value)
* Write RFLAGS. The Trap Flag (0x100) is masked off: setting it here would
* single-step the very next instruction into traphandler() with no tracing
* mode armed, which exits wsh. DF/AC and the rest are honored -- intended for
* use right before a libcall() to exercise direction-flag / alignment paths.
*/
static int eflags_set(lua_State * L)
{
#if defined(__amd64__)
	unsigned long long fl = (unsigned long long) luaL_checkinteger(L, 1);
	fl &= ~0x100ULL;                 /* never hand ourselves a Trap Flag */
	asm volatile("push %0; popfq" :: "r"(fl) : "cc");
#else
	(void)L;
#endif
	return 0;
}

/**
* fsbase_get() -> addr   (and gsbase_get())
* Return the thread-pointer base held in FS (resp. GS). This is the anchor of
* the thread-local storage block and of the stack canary; errno and other
* __thread globals live at negative offsets from it. Uses arch_prctl (always
* available) rather than rdfsbase (which faults unless the kernel enabled it).
*/
static int fsbase_get(lua_State * L)
{
#if defined(__amd64__) && defined(__linux__)
	unsigned long long base = 0;
	if (syscall(SYS_arch_prctl, ARCH_GET_FS, &base) != 0) {
		lua_pushnil(L);
		lua_pushstring(L, strerror(errno));
		return 2;
	}
	lua_pushinteger(L, (lua_Integer) base);
	return 1;
#else
	lua_pushnil(L);
	lua_pushstring(L, "fsbase_get: x86_64 only");
	return 2;
#endif
}

static int gsbase_get(lua_State * L)
{
#if defined(__amd64__) && defined(__linux__)
	unsigned long long base = 0;
	if (syscall(SYS_arch_prctl, ARCH_GET_GS, &base) != 0) {
		lua_pushnil(L);
		lua_pushstring(L, strerror(errno));
		return 2;
	}
	lua_pushinteger(L, (lua_Integer) base);
	return 1;
#else
	lua_pushnil(L);
	lua_pushstring(L, "gsbase_get: x86_64 only");
	return 2;
#endif
}

/*
void enable_trace(void){
	if(prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY, 0, 0, 0)){	// Anyone can trace us
		printf("ERROR: prctl() %s\n", strerror(errno));
		return;
	}
}

int pause_on(int syscall_req, int syscall) {
    if(syscall == syscall_req)
        do {
            char buf[2];
            fgets(buf, sizeof(buf), stdin); // waits until enter to continue
        } while(0);
}

#include "reversetrace/syscalls.h"
#include "reversetrace/syscallents.h"

const char *syscall_name(int scn) {
    struct syscall_entry *ent;
    static char buf[128];
    if (scn <= MAX_SYSCALL_NUM) {
        ent = &syscalls[scn];
        if (ent->name)
            return ent->name;
    }
    snprintf(buf, sizeof buf, "sys_%d", scn);
    return buf;
}

long get_register(pid_t child, int off) {
    return ptrace(PTRACE_PEEKUSER, child, 8*off, NULL);
}

long get_syscall_arg(pid_t child, int which) {
    switch (which) {
#ifdef __amd64__
    case 0: return get_register(child, rdi);
    case 1: return get_register(child, rsi);
    case 2: return get_register(child, rdx);
    case 3: return get_register(child, r10);
    case 4: return get_register(child, r8);
    case 5: return get_register(child, r9);
#else
    case 0: return get_register(child, ebx);
    case 1: return get_register(child, ecx);
    case 2: return get_register(child, edx);
    case 3: return get_register(child, esi);
    case 4: return get_register(child, edi);
    case 5: return get_register(child, ebp);
#endif
    default: return -1L;
    }
}

int do_tracer(pid_t child, int syscall_req) {
    int status;
    int retval;

	usleep(100); // Let the child give us permission to trace it via prctl()
	if (ptrace(PTRACE_ATTACH, child, (void *)0L, (void *)0L)) {
	    fprintf(stderr, "Cannot attach to TID %d: %s.\n", child, strerror(errno));
	    return 1;
	}


    waitpid(child, &status, 0);
//	printf("STOPPED\n");

    ptrace(PTRACE_SETOPTIONS, child, 0, PTRACE_O_TRACESYSGOOD);
    while(1) {
        if (wait_for_syscall(child) != 0){
            break;
	}
        print_syscall(child, syscall_req);

        if (wait_for_syscall(child) != 0){
            break;
	}

        retval = get_register(child, eax);

	if((retval >= 0)&&(retval <= 4096)){
	        fprintf(stderr, "%d\n", retval);
	} else if((retval <= -1)&&(retval >= -128)){
	        fprintf(stderr, "%d\n", retval);
	}else{
	        fprintf(stderr, "0x%x\n", retval);
	}
    }
    return 0;
}

int wait_for_syscall(pid_t child) {
    int status;
    while (1) {
        ptrace(PTRACE_SYSCALL, child, 0, 0);
        waitpid(child, &status, 0);
        if (WIFSTOPPED(status) && WSTOPSIG(status) & 0x80){
            return 0;
	}
        if (WIFEXITED(status)){
            return 1;
	}
        fprintf(stderr, "[stopped %d (%x)]\n", status, WSTOPSIG(status));
    }
}

void print_syscall_args(pid_t child, int num) {
    struct syscall_entry *ent = NULL;
    int nargs = SYSCALL_MAXARGS;
    int i;
    char *strval;

    if (num <= MAX_SYSCALL_NUM && syscalls[num].name) {
        ent = &syscalls[num];
        nargs = ent->nargs;
    }
    for (i = 0; i < nargs; i++) {
        long arg = get_syscall_arg(child, i);
        fprintf(stderr, "0x%lx", arg);

        if (i != nargs - 1)
            fprintf(stderr, ", ");
    }
}

void print_syscall(pid_t child, int syscall_req) {
    int num;
    num = get_register(child, orig_eax);

    fprintf(stderr, "%s(", syscall_name(num));
    print_syscall_args(child, num);
    fprintf(stderr, ") = ");

    if( syscall_req <= MAX_SYSCALL_NUM) {
        pause_on( num, syscall_req);
    }
}
*/

#ifdef HAS_ASAN
ATTRIBUTE_NO_SANITIZE_ADDRESS
size_t mystrlen(char *ptr)
{
	unsigned int ret = 0;

	while(ptr[ret] != 0){ ret++;}

	return ret;
}

ATTRIBUTE_NO_SANITIZE_ADDRESS
void *mymemset(void *s, int c, size_t n)
{
	unsigned int i = 0;
	char *ptr = 0;

	ptr = s;
	for(i = 0; i < n ; i++){
		ptr[i] = c;
	}

	return s;
}
#else
#define mystrlen strlen
#define mymemset memset
#endif


#define WSH_RET_STRING_MAX 4096

/*
 * Kernel-mediated memory read.
 * Preserve errno for native-call instrumentation.
 */
static ssize_t wsh_safe_read(void *dst,
                             const void *src,
                             size_t len)
{
    int fd[2];
    int saved_errno = errno;
    ssize_t result = -1;
    ssize_t n;
    size_t done = 0;

#ifdef __GNU__
    /* GNU/Hurd: the write()-to-pipe EFAULT probe below is not crash-safe
     * here. Hurd's write() marshals the user buffer in-process (Mach IPC)
     * instead of a kernel copyin that returns EFAULT, so an unmapped src is
     * dereferenced and faults rather than returning -1 -- and this runs in
     * libcall() post-processing, where a fault is fatal. No reliable
     * in-process mapped-check exists, so decline: ret_copy_page_string()
     * falls back to the integer path and never dereferences the pointer.
     * Cosmetic only (return-value stringification); TAG/SAL data unaffected. */
    (void)dst; (void)src; (void)len;
    return -1;
#endif

    if (len == 0)
        return 0;

    if (len > 512)
        len = 512;

    if (pipe(fd) != 0)
        goto out;

    do {
        n = write(fd[1], src, len);
    } while (n < 0 && errno == EINTR);

    if (n <= 0)
        goto close_pipe;

    while (done < (size_t)n) {
        ssize_t r = read(fd[0],
                         (char *)dst + done,
                         (size_t)n - done);

        if (r < 0 && errno == EINTR)
            continue;

        if (r <= 0)
            break;

        done += (size_t)r;
    }

    if (done)
        result = (ssize_t)done;

close_pipe:
    close(fd[0]);
    close(fd[1]);

out:
    errno = saved_errno;
    return result;
}

static int ret_copy_page_string(const void *ptr,
                                char *buf,
                                size_t capacity)
{
    uintptr_t addr = (uintptr_t)ptr;
    long page_size = sysconf(_SC_PAGESIZE);
    size_t room;
    size_t done = 0;

    if (!addr || addr == UINTPTR_MAX ||
        page_size <= 0 || capacity == 0)
        return 0;

    room = (size_t)page_size -
           addr % (size_t)page_size;

    if (room > capacity)
        room = capacity;

    while (done < room) {
        ssize_t n = wsh_safe_read(
            buf + done,
            (const void *)(addr + done),
            room - done
        );

        if (n <= 0)
            return 0;

        for (size_t i = 0; i < (size_t)n; i++) {
            unsigned char c = buf[done + i];

            if (c == '\0') {
                /* An empty string carries no text: return the address, or
                 * the pointer is lost and eg. free(calloc(1, 16)) breaks. */
                return (done + i) ? 1 : 0;
            }

            if (c > 0x7f)
                return 0;
        }

        done += (size_t)n;
    }

    return 0;
}

/**
* Main wrapper around a library call.
* This function returns 9 values: ret (returned by library call), errno, firstsignal, total number of signals, firstsicode, firsterrno, faultaddr, reason, context
*/
static int libcall(lua_State * L)
{
	unsigned long int *arg[10] = { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
	unsigned int i = 0;
	void *(*f) (void *arg1, void *arg2, void *arg3, void *arg4, void *arg5, void *arg6, void *arg7, void *arg8) = 0;
	void *ret = 0;
	int callerrno = 0;
	int argnum = 0;
	static void *base_ptr = 0;

	// Save the caller's post-processing state: Lua code run from storerun()
	// may itself go through libcall() (nested call).
	sig_atomic_t saved_post = wsh_in_post;
	wsh_in_post = 0;
	wsh_internal_fault = 0;

	// Same for its recovery point: a nested call overwrites longjmp_ptr.
	__typeof__(wsh->longjmp_ptr) saved_jmp;
	sig_atomic_t saved_jmp_ok = wsh_jmp_ok;
	if (saved_jmp_ok) {
		memcpy(&saved_jmp, &wsh->longjmp_ptr, sizeof(saved_jmp));
	}
	wsh_jmp_ok = 0;

	alarm(wsh_call_timeout);

	for (i = 0; i < 10; i++) {
		if (lua_isnil(L, i + 1)) {
			arg[i] = 0;
		} else if (lua_type(L, i + 1) == LUA_TNUMBER) {
			arg[i] = (unsigned long) lua_tointeger(L, i + 1);
		} else if (lua_type(L, i + 1) == LUA_TSTRING) {
			arg[i] = luaL_checkstring(L, i + 1);
		} else if (lua_istable(L, i + 1)) {
		} else if (lua_isfunction(L, i + 1)) {
			arg[i] = lua_tocfunction(L, i + 1);
		} else if (lua_iscfunction(L, i + 1)) {
			arg[i] = lua_touserdata(L, i + 1);
		} else if (lua_isuserdata(L, i + 1)) {
			arg[i] = lua_touserdata(L, i + 1);
		} else {
			arg[i] = 0;
		}
	}

	wsh->firstsignal = 0;
	wsh->firstsicode = 0;
	wsh->totsignals = 0;
	errno = 0;
	wsh->btcaller = 0;
	wsh->firsterrno = 0;
	wsh->faultaddr = 0;
	wsh->reason = 0;

	if (!wsh->errcontext) {
		wsh->errcontext = calloc(1, sizeof(ucontext_t));
	}

	memset(wsh->errcontext, 0x00, sizeof(ucontext_t));

	/**
	* Make the library call
	*/
	f = arg[0];
	wsh->interrupted = 0;

	if (!sigsetjmp(wsh->longjmp_ptr, 1)){ // This is executed only the first time // save stack context + signals
		wsh_jmp_ok = 1;

		// Save address of base pointer
		base_ptr = __builtin_frame_address(0);

		// Set align flag
		if(wsh->trace_unaligned){
			wsh->sigbus_count = 0;
			wsh->sigbus_hash = 0;
			set_align_flag();
		}

		// Set trace flag
		if(wsh->trace_singlestep){
			set_trace_flag();
			wsh->singlestep_count = 0;
			wsh->singlestep_hash = 0;
		}

		// Set branch flag
		if(wsh->trace_singlebranch){
			set_branch_flag();
			wsh->singlebranch_count = 0;
			wsh->singlebranch_hash = 0;
			set_trace_flag();
		}

		// Arm globals tracing: poison data (while still writable), then
		// mprotect the in-scope data sections to PROT_NONE so every read/write
		// during the call faults into sighandler() and is logged.
		if(wsh->trace_globals){
			wsh->globals_log_count = 0;
			wsh->globals_hash = 0;
			if(wsh->globals_poison){
				globals_poison_sections();
			}
			globals_protect_sections();
		}

		wsh_in_call = 1;
		if (wsh->opt_verbose) {   /* --- DIAG: what are we really about to call, and is sp sane? --- */
			Dl_info _di; void *_sp;
			_sp = __builtin_frame_address(0);
			if (dladdr((void *)f, &_di))
				fprintf(stderr, "[libcall] f=%p sym=%s lib=%s sp=%p sp%%16=%lu\n",
					(void *)f, _di.dli_sname ? _di.dli_sname : "?",
					_di.dli_fname ? _di.dli_fname : "?", _sp, (unsigned long)_sp & 15);
			else
				fprintf(stderr, "[libcall] f=%p dladdr-FAIL sp=%p sp%%16=%lu\n",
					(void *)f, _sp, (unsigned long)_sp & 15);
			fflush(stderr);
		}
		ret = f(arg[1], arg[2], arg[3], arg[4], arg[5], arg[6], arg[7], arg[8]);
		wsh_in_call = 0;

	}else{
		wsh_in_call = 0;
		ret = -1;
	}

	/* FP-environment hygiene.  A signal taken during the call, followed by the
	 * longjmp out of sighandler (which bypasses the kernel's sigreturn and thus
	 * its restore of the FPU/SSE control word on some systems, e.g. FreeBSD),
	 * can leave floating-point exceptions UNMASKED.  Post-processing and Lua
	 * hooks then do ordinary math (math.log of a value derived from a faulted
	 * call, size formatting, ...) and a benign NaN-producing op would trap as
	 * SIGFPE and kill the interpreter.  wsh never asked to trap on arithmetic,
	 * so restore the default (all-masked) environment before any further FP. */
	fesetenv(FE_DFL_ENV);

	// The call is over (returned, faulted or timed out): disarm the timeout
	// BEFORE any post-processing. Post-processing (backtrace, result table,
	// storerun() in Lua) can take seconds on slow targets; with the alarm
	// still armed it used to be interrupted, longjmp'd back here, restarted,
	// and interrupted again -- an endless [SIGALRM] Timeout loop.
	alarm(0);

	// From here on, any fault is wsh's own (see wsh_in_post).
	wsh_in_post = 1;

	unsigned int n = 0, j = 0, notascii = 0;

	// Unset trace flag
	if(wsh->trace_singlestep){
		unset_trace_flag();

		printf("Total: %u instructions traced\n", wsh->singlestep_count);
		printf("Execution hash: ss:%016llx\n", wsh->singlestep_hash);
	}

	// Unset branch flag
	if(wsh->trace_singlebranch){
		unset_trace_flag();
		unset_branch_flag();

		printf("Total: %u blocks traced\n", wsh->singlebranch_count);
		printf("Execution hash: b:%016llx\n", wsh->singlebranch_hash);
	}

	// Unset align flag
	if(wsh->trace_unaligned){
		unset_align_flag();

		printf("Total: %u misaligned access traced\n", wsh->sigbus_count);
		printf("Execution hash: u:%016llx\n", wsh->sigbus_hash);
	}

	// Disarm globals tracing. Always restore protections here: if the call
	// longjmp'd back on a real crash we still arrive here, and leaving data
	// sections at PROT_NONE would wedge the interpreter on the next access.
	if(wsh->trace_globals){
		globals_unprotect_sections();

		printf("Total: %u global accesses traced\n", wsh->globals_log_count);
		printf("Execution hash: g:%016llx\n", wsh->globals_hash);
	}

	callerrno = errno;

	// Ensure base pointer integrity, detect stack buffer overflows
	if(wsh->opt_verbose){
		fprintf(stderr, "delta stack frame: %td (%p %p) mapped ? %d\n", (char *)base_ptr - (char *)__builtin_frame_address(0), base_ptr, __builtin_frame_address(0), !msync((long int)__builtin_frame_address(0) & (long int)~0xfff, 4096, 0));
	}


	/**
	* Analyse return value
	*/

    char retval_buf[WSH_RET_STRING_MAX];

    if (ret_copy_page_string(ret, retval_buf,
                             sizeof(retval_buf))) {
        lua_pushstring(L, retval_buf);
    } else {
        lua_pushinteger(L, (lua_Integer)(uintptr_t)ret);
    }

    int retval_index = lua_absindex(L, -1);


	if (callerrno && !wsh->reason) {
		fprintf(stderr, "ERROR: %s (%u)\n", strerror(callerrno), callerrno);
	}

	/**
	* Learn prototypes
	*/
#if UINTPTR_MAX > 0xFFFFFFFFUL
	if((wsh->reason)&&(wsh->faultaddr >= 0x40000000)&&(wsh->faultaddr <= 0x7f0000000000)){
#else
	/*
	* 32-bit: xalloc()/ralloc() test buffers are mapped at
	* (default_poison + n) * XALLOC_ADDR_MULTIPLIER = 0x06100000 and up, far
	* below 0x40000000. The 64-bit lower bound silently discarded every fault
	* on them (only the 0x4X4X4X4X constants could ever produce a TAG). Use
	* the lowest possible xalloc() mapping as the floor instead; 64-bit
	* targets keep the original bounds so their results are unchanged.
	*/
	if((wsh->reason)&&(wsh->faultaddr >= ((unsigned long)default_poison * XALLOC_ADDR_MULTIPLIER - 0x1000))){
#endif
		learn_proto(arg, wsh->faultaddr, wsh->reason);
	}

	/**
	*
	* Create output execution context table
	*
	*/
	/* create result table */
	lua_newtable(L);

	/**
	* Push raw return value to lua table: the first return value is converted
	* to a Lua string when it points to (non-empty) ASCII data, which
	* loses the address. ctx.retptr always holds it, eg:
	*   s, ctx = strdup("hello"); free(ctx.retptr)
	*/
	lua_pushstring(L, "retptr");		/* push key */
	lua_pushinteger(L, (lua_Integer)(uintptr_t)ret);
        lua_settable(L, -3);

	/**
	* Push errno to lua table
	*/
	lua_pushstring(L, "errno");		/* push key */
	lua_pushinteger(L, callerrno);
        lua_settable(L, -3);

	/**
	* Push strerror(errno) to lua table
	*/
	lua_pushstring(L, "errnostr");		/* push key */
	lua_pushstring(L, strerror(callerrno));		/* push key */
        lua_settable(L, -3);

	/**
	* Push number of global-variable accesses observed during the call.
	* The full per-access detail (address, section, RIP, symbol, R/W) is
	* available via globals_show().
	*/
	lua_pushstring(L, "globals");		/* push key */
	lua_pushinteger(L, wsh->trace_globals ? wsh->globals_log_count : 0);
        lua_settable(L, -3);

	/**
	* Push globals execution hash to lua table
	*/
	lua_pushstring(L, "ghash");		/* push key */
	if (wsh->trace_globals && wsh->globals_hash) {
		char hashbuf[32];
		snprintf(hashbuf, sizeof(hashbuf), "g:%016llx", wsh->globals_hash);
		lua_pushstring(L, hashbuf);
	} else {
		lua_pushnil(L);
	}
        lua_settable(L, -3);

	/**
	* Push first signal
	*/
//	lua_pushstring(L, "fsig");		/* push key */
//	lua_pushinteger(L, wsh->firstsignal);
//        lua_settable(L, -3);

	/**
	* Push counts of atomic and write accesses for thread-safety analysis.
	* - atomics: accesses using LOCK prefix / LDXR / LDREX (mutex ops)
	* - writes:  non-atomic write accesses to globals
	*/
	if (wsh->trace_globals && wsh->globals_log) {
		unsigned int _g_atomics = 0, _g_writes = 0;
		unsigned int _gi;
		for (_gi = 0; _gi < wsh->globals_log_count; _gi++) {
			if (wsh->globals_log[_gi].is_atomic)
				_g_atomics++;
			else if (wsh->globals_log[_gi].fault == FAULT_WRITE)
				_g_writes++;
		}
		lua_pushstring(L, "atomics");
		lua_pushinteger(L, _g_atomics);
		lua_settable(L, -3);

		lua_pushstring(L, "writes");
		lua_pushinteger(L, _g_writes);
		lua_settable(L, -3);
	}

	/**
	* Push first signal name
	*/
	lua_pushstring(L, "signal");		/* push key */
	lua_pushstring(L, wsh->firstsignal ? signaltoname(wsh->firstsignal) : "");
        lua_settable(L, -3);

	/**
	* Push total of signals emmited during this libcall
	*/
//	lua_pushstring(L, "nsignals");		/* push key */
//	lua_pushinteger(L, wsh->totsignals);
//        lua_settable(L, -3);

	/**
	* Push first errno
	*/
//	lua_pushstring(L, "ferrno");		/* push key */
//	lua_pushinteger(L, wsh->firsterrno);
//        lua_settable(L, -3);

	/**
	* Push first sicode
	*/
//	lua_pushstring(L, "fcode");		/* push key */
//	lua_pushinteger(L, wsh->firstsicode);
//        lua_settable(L, -3);

	/**
	* Push first sicode name
	*/
	lua_pushstring(L, "sicode");		/* push key */
//	lua_pushinteger(L, wsh->firstsicode);
	siginfo_t *s;
	s = calloc(1, sizeof(siginfo_t));
	s->si_code = wsh->firstsicode;
	lua_pushstring(L, sicode_strerror(wsh->firstsignal, s));		/* push value */
	free(s);
        lua_settable(L, -3);

	/**
	* Address of last caller in backtrace
	*/
	symbols_t *symbt = symbol_from_addr(wsh->btcaller);
	if(symbt){
		lua_pushstring(L, "caller");		/* push key */
		lua_pushstring(L, symbt->symbol);
	        lua_settable(L, -3);
	}

//	if(wsh->btcaller){
		lua_pushstring(L, "calleraddr");		// push key 
//		lua_pushlightuserdata(L, wsh->btcaller);
		lua_pushinteger(L, wsh->btcaller);
		lua_settable(L, -3);
//	}

	/**
	* Push fault address
	*/
	lua_pushstring(L, "faultaddr");		/* push key */
//	if(wsh->faultaddr){
//		lua_pushlightuserdata(L, wsh->faultaddr);
//	}else{
//		lua_pushinteger(L, 0);
//	}
	lua_pushinteger(L, wsh->faultaddr);
        lua_settable(L, -3);

	/**
	* Push reason
	*/
//	lua_pushstring(L, "reason");		/* push key */
//	lua_pushinteger(L, wsh->reason);
//        lua_settable(L, -3);


	/**
	* Push mode
	*/
	lua_pushstring(L, "mode");		/* push key */
	switch(wsh->reason){
	case 1:
		lua_pushstring(L, "READ");		/* push value */
		break;
	case 2:
		lua_pushstring(L, "WRITE");		/* push value */
		break;
	case 4:
		lua_pushstring(L, "EXEC");		/* push value */
		break;
	case 0:
	default:
		lua_pushinteger(L, wsh->reason);	/* push value */
		break;
	}	
        lua_settable(L, -3);

	/** 
	* Push errctx
	*/
//	lua_pushstring(L, "reg");		/* push key */
//	lua_pushinteger(L, wsh->totsignals ? wsh->errcontext : 0);
//        lua_settable(L, -3);

	/**
	* Push pointer to ucontext
	*/
//	lua_pushstring(L, "errctx");		/* push key */
//	lua_pushinteger(L, wsh->errcontext);
//        lua_settable(L, -3);


	/**
	* Push arguments as a new table
	*/

	lua_pushstring(L, "arg");		/* push key */
	lua_createtable(L,6,0);

	argnum = 0;
	for(j=1;j<=6;j++){
		char argname[10];
		memset(argname, 0x00, 10);
		snprintf(argname, 9, "arg%u", j);
		if(arg[j]){
			lua_pushstring(L, argname);		/* push key */
			lua_pushinteger(L, arg[j]);
			lua_settable(L, -3);
			argnum++;
		}
	}

        lua_settable(L, -3);


	/**
	* Push number of non NULL arguments
	*/
	lua_pushstring(L, "argnum");		/* push key */
	lua_pushinteger(L, argnum);
	lua_settable(L, -3);


	/**
	* Push retval
	*/

    lua_pushstring(L, "retval");
    lua_pushvalue(L, retval_index);
    lua_settable(L, -3);


	/**
	* Push libcall/libname
	*/
//	lua_pushstring(L,"caller");		/* key */
//	lua_pushinteger(L, arg[0]);
//	lua_settable(L, -3);

	symbols_t *symlib = public_symbol_from_addr(arg[0]);
	if (!symlib) { symlib = symbol_from_addr(arg[0]); }
	if (!symlib) { symlib = ifunc_symbol_from_resolved_addr(arg[0]); } /* glibc IFUNC fallback */
	symbols_t *symimpl = symbol_from_addr(arg[0]);
	if(symlib){
		lua_pushstring(L,"alibcall");		/* key */
		lua_pushstring(L, symlib->symbol);
		lua_settable(L, -3);

		lua_pushstring(L,"alibname");		/* key */
		lua_pushstring(L, symlib->libname);
		lua_settable(L, -3);
	}
	if(symimpl){
		lua_pushstring(L,"alibimpl");		/* key */
		lua_pushstring(L, symimpl->symbol);
		lua_settable(L, -3);
	}

	// This function returns 9 values: ret (returned by library call), errno, firstsignal, total number of signals, firstsicode, firsterrno, faultaddr, reason, context

	/**
	* Invoke store running function on context
	*/

	lua_getglobal(L, "storerun");
	lua_pushvalue(L,-2);
	if(lua_pcall(L, 1, 1, 0)){
		if(wsh->opt_verbose){
			printf("ERROR: calling function storerun() in libcall() %s\n", lua_tostring(L, -1));
		}
	}
	lua_pop(L,1);

	// This frame is about to disappear: restore the caller's recovery point,
	// or mark that there is none.
	wsh_jmp_ok = 0;
	if (saved_jmp_ok) {
		memcpy(&wsh->longjmp_ptr, &saved_jmp, sizeof(saved_jmp));
		wsh_jmp_ok = 1;
	}
	wsh_in_post = saved_post;

	return 2;
}

/**
* Append a command to internal lua buffer
*/
int luabuff_append(char *cmd){

	/**
	* Allocate wsh->luabuff if it hasn't been initialized
	*/
	if(!wsh->luabuff){
		wsh->luabuff = calloc(1, 4096);
		wsh->luabuffsz = 4096;
	}

	/**
	* Extend wsh->luabuff by one page if necessary
	*/
	if(strlen(wsh->luabuff) + strlen(cmd) >= wsh->luabuffsz){
		wsh->luabuff = realloc(wsh->luabuff, wsh->luabuffsz + 4096);
		wsh->luabuffsz += 4096;
	}

	/**
	* Append buffer
	*/
	strcat(wsh->luabuff, cmd);

	return 0;
}

/**
* Extract just the function name from a fully qualified name
*/
char* extract_function_name(const char* full_name) {
    if (!full_name) return NULL;
    
    char* result = strdup(full_name);
    char* name = result;
    
    // Remove parameters - find first '(' and truncate there
    char* params = strchr(name, '(');
    if (params) {
        *params = '\0';
    }
    
    // Remove template parameters - find first '<' and truncate there
    char* templates = strchr(name, '<');
    if (templates) {
        *templates = '\0';
    }
    
    // For Rust/C++: extract last component after final '::'
    char* last_colon = strstr(name, "::");
    char* function_start = name;
    
    while (last_colon) {
        function_start = last_colon + 2;
        last_colon = strstr(function_start, "::");
    }
    
    // If we found a different start point, move the string
    if (function_start != name) {
        memmove(name, function_start, strlen(function_start) + 1);
    }
    
    return result;
}

/**
* Detect if a given symbol is a Rust symbol
*/
int is_likely_rust_symbol(const char *symbol)
{
	if (!symbol)
		return 0;

	// Definitive Rust v0 mangling
	if (strncmp(symbol, "_R", 2) == 0) {
		return 1;
	}
	// Legacy Rust symbols (Itanium-style but with Rust characteristics)
	if (strncmp(symbol, "_ZN", 3) == 0) {
		// Look for Rust hash suffixes: ::h[16 hex digits]E
		if (strstr(symbol, "17h") && strlen(symbol) > 20) {
			// Check if it ends with 16 hex chars + E
			char *h_pos = strstr(symbol, "17h");
			if (h_pos && strlen(h_pos) >= 19) {
				char *end = h_pos + 3 + 16;	// "17h" + 16 hex chars
				if (*end == 'E' || *(end + 1) == 'E') {
					return 1;
				}
			}
		}
		// Look for common Rust crate names
		if (strstr(symbol, "3std") ||	// std::
		    strstr(symbol, "4core") ||	// core::
		    strstr(symbol, "5alloc") ||	// alloc::
		    strstr(symbol, "4proc") ||	// proc_macro::
		    strstr(symbol, "4test")) {	// test::
			return 1;
		}
		// Look for Rust-specific patterns
		if (strstr(symbol, "4main") ||	// main function
		    strstr(symbol, "5panic") ||	// panic functions
		    strstr(symbol, "6Option") ||	// Option<T>
		    strstr(symbol, "6Result")) {	// Result<T>
			return 1;
		}
	}

	return 0;
}

/**
* Attempt to demangle Rust or C++ functions
*/
char* universal_demangle(const char* symbol) {
    char* demangled = NULL;
    
    if (strncmp(symbol, "_R", 2) == 0 || 
        (strncmp(symbol, "_ZN", 3) == 0 && is_likely_rust_symbol(symbol))) {
        // Rust symbol - always need post-processing
        char* full = rust_demangle(symbol);
        if (full) {
            demangled = extract_function_name(full);
            free(full);
        }
    } else if (strncmp(symbol, "_Z", 2) == 0) {
        // C++ symbol - try different flag combinations
        
        // Try without parameters first
        demangled = cplus_demangle(symbol, DMGL_ANSI);
        
        if (demangled) {
            // Still might have parameters, clean up
            char* cleaned = extract_function_name(demangled);
            free(demangled);
            demangled = cleaned;
        }
    }
    
    return demangled ? demangled : strdup(symbol);
}

#if defined(__NetBSD__) || (defined(__OpenBSD__) && defined(__mips__))
/*
 * Load base of the object currently being scanned, set by the caller just
 * before scan_syms(). On NetBSD scan_syms() runs inside a dl_iterate_phdr()
 * callback, which holds ld.elf_so's exclusive rtld lock; any dl* call
 * (dlopen/dlsym via resolve_addr) re-enters that lock and self-deadlocks.
 * So NetBSD derives the runtime address as base + st_value instead.
 */
static unsigned long int wsh_scan_base;
#endif

void scan_syms(char *dynstr, Elf_Sym * sym, unsigned long int sz, char *libname, unsigned int nsym)
{
    unsigned int cnt = 0;
    char *htype = 0;
    unsigned long int address = 0;
    char *demangled = 0, *symname = 0;
    unsigned int func = 0;
    unsigned int j = 0;
    unsigned skip_bl = 0;
    char newname[1024];
    char *luacmd = 0;

    if (wsh->opt_verbose) {
        printf("    * scan_syms: %s, nsym=%u, sz=%lu\n", libname, nsym, sz);
    }

#ifdef __GLIBC__
    while ((sym)&&(!msync((void *)((unsigned long)sym & ~((unsigned long)getpagesize()-1)), getpagesize(), 0))) {
#else
    // FIXED: Use the provided nsym parameter properly
    for (unsigned int cnt = 0; cnt < nsym && sym; cnt++, sym++) {
#endif
        func = 0;
        if (sym->st_name >= sz) {
            if (wsh->opt_verbose) {
                printf("    * Breaking: st_name (%u) >= sz (%lu)\n", sym->st_name, sz);
            }
            break;
        }
        
        symname = dynstr + sym->st_name;
        
        // Add debug output for first few symbols
        if (wsh->opt_verbose && cnt < 5) {
            printf("    * Symbol[%u]: %s (type: %u, addr: %lx)\n", 
                   cnt, symname, ELF_ST_TYPE(sym->st_info), sym->st_value);
        }

        // Rest of function continues as before...
        switch (ELF_ST_TYPE(sym->st_info)) {
        case STT_GNU_IFUNC:
        case STT_FUNC:
            htype = "Function";
            func = 1;
            break;
        case STT_OBJECT:
            htype = "Object";
            break;
        case STT_SECTION:
            htype = "Section";
            break;
        case STT_FILE:
            htype = "File";
            break;
        case STT_NOTYPE:
        case STT_NUM:
        case STT_LOPROC:
        case STT_HIPROC:
        default:
            htype = 0;
            break;
        }

#if defined(__NetBSD__) || (defined(__OpenBSD__) && defined(__mips__))
        /* No dl* here: see wsh_scan_base note. Undefined (imported)
         * symbols have st_value == 0 and are skipped as before. */
        address = sym->st_value
               ? (wsh_scan_base + (unsigned long int) sym->st_value)
               : (unsigned long int) -1;
#else
        if (symname) {
            address = resolve_addr(symname, libname);
        } else {
            address = (unsigned long int) -1;
        }
#endif

        demangled = universal_demangle(symname);

        if (strlen(symname) && (htype) && (address != (unsigned long int) -1) && (address)) {
            skip_bl = 0;

            for(j=0; j < sizeof(lua_blacklist)/sizeof(char*);j++){
                if((strlen(symname) == strlen(lua_blacklist[j]))&&(!strncmp(lua_blacklist[j] ,symname, strlen(lua_blacklist[j])))){
                    skip_bl = 1;
                }
            }

            for(j=0; j < sizeof(lua_default_functions)/sizeof(char*);j++){
                if((strlen(symname) == strlen(lua_default_functions[j]))&&(!strncmp(lua_default_functions[j] ,symname, strlen(lua_default_functions[j])))){
                    skip_bl = 1;
                }
            }
            
            if(skip_bl){
#ifdef DEBUG
                printf(" * blacklisted function name: %s\n", symname);
#endif
            } else if (func) {
                memset(newname, 0x00, 1024);
                snprintf(newname, 1023, "reflect_%s", symname);
                lua_pushcfunction(wsh->L, (void *) address);
                lua_setglobal(wsh->L, newname);

                luacmd = calloc(1, 1024);
                snprintf(luacmd,1023, "function %s (a, b, c, d, e, f, g, h) j,k = libcall(%s, a, b, c, d, e, f, g, h); return j, k; end\n", demangled, newname);
                luabuff_append(luacmd);
                free(luacmd);
#if defined(__NetBSD__) || (defined(__OpenBSD__) && defined(__mips__))
                /* No dl* inside dl_iterate_phdr (rtld deadlock on NetBSD):
                 * register with the resolved address + known binding. */
                add_symbol(demangled, libname, "Function",
                           symbol_tobind(ELF_ST_BIND(sym->st_info)),
                           (unsigned long int) sym->st_value, 0, address);
#else
                scan_symbol(demangled, libname, ELF_ST_BIND(sym->st_info));
#endif
            } else {
#if defined(__NetBSD__) || (defined(__OpenBSD__) && defined(__mips__))
                add_symbol(symname, libname, htype,
                           symbol_tobind(ELF_ST_BIND(sym->st_info)),
                           (unsigned long int) sym->st_value, sym->st_size, address);
                if (msync((void *)(address & ~((unsigned long)getpagesize()-1)), getpagesize(), 0) == 0) {
                    lua_pushlstring(wsh->L, (char *) address, sym->st_size);
                    lua_setglobal(wsh->L, symname);
                }
#else
                if((!scan_symbol(symname, libname, ELF_ST_BIND(sym->st_info)))&&(msync((void *)(address & ~((unsigned long)getpagesize()-1)), getpagesize(), 0) == 0)) {
                    lua_pushlstring(wsh->L, (char *) address, sym->st_size);
                    lua_setglobal(wsh->L, symname);
                }
#endif
            }
        }

        free(demangled);
        
#ifdef __GLIBC__
        cnt++;
        sym++;
#endif
    }
    
    if (wsh->opt_verbose) {
        printf("    * scan_syms complete: processed %u symbols from %s\n", cnt, libname);
    }
}

void parse_dyn(struct link_map *map)
{
	Elf_Dyn *dyn;
	unsigned int cnt = 0;

	char *dynstr = 0;
	Elf_Sym *dynsym = 0;
	unsigned int dynstrsz = 0;
//	char *sec_init = 0;
//	char *sec_fini = 0;
//	char *sec_initarray = 0;
//	unsigned long int sec_initarraysz = 0;
//	char *sec_finiarray = 0;
//	unsigned long int sec_finiarraysz = 0;

	dyn = map->l_ld;

	/**
	* Walk the array of ELF_Dyn once looking for critical sections
	*/
	while ((dyn) && (dyn->d_tag != DT_NULL)) {
		cnt++;

		switch (dyn->d_tag) {

		case DT_NULL:
		case DT_NEEDED:
		case DT_HASH:
		case DT_RELA:
		case DT_RELASZ:
		case DT_RELAENT:
		case DT_SYMENT:
		case DT_SONAME:
		case DT_RPATH:
		case DT_SYMBOLIC:
		case DT_REL:
		case DT_RELSZ:
		case DT_RELENT:
		case DT_PLTREL:
		case DT_DEBUG:
		case DT_TEXTREL:
		case DT_JMPREL:
#ifdef DT_NUM
		case DT_NUM:
#endif
		case DT_LOPROC:
		case DT_HIPROC:
#if defined(DT_PROCNUM) && DT_PROCNUM != DT_NULL
		case DT_PROCNUM:
#endif
		case DT_VERSYM:
		case DT_VERDEF:
		case DT_VERDEFNUM:
		case DT_VERNEED:
		case DT_VERNEEDNUM:
		case 0x6ffffef5:
			break;

		case DT_STRTAB:
			dynstr = (char *) dyn->d_un.d_val;
			break;
		case DT_SYMTAB:
			dynsym = (Elf_Sym *) dyn->d_un.d_val;
			break;
		case DT_STRSZ:
			dynstrsz = dyn->d_un.d_val;
			break;
		case DT_INIT:
//			sec_init = (char *) dyn->d_un.d_val;
			break;
		case DT_FINI:
//			sec_fini = (char *) dyn->d_un.d_val;
			break;
		case DT_INIT_ARRAY:
//			sec_initarray = (char *) dyn->d_un.d_val;
			break;
		case DT_INIT_ARRAYSZ:
//			sec_initarraysz = dyn->d_un.d_val;
			break;
		case DT_FINI_ARRAY:
//			sec_finiarray = (char *) dyn->d_un.d_val;
			break;
		case DT_FINI_ARRAYSZ:
//			sec_finiarraysz = dyn->d_un.d_val;
			break;

		case DT_PLTGOT:
//                      pltgot  = (void *) dyn->d_un.d_val;
			break;
		case DT_PLTRELSZ:
//                      pltsz  = dyn->d_un.d_val / 16;
			break;
		default:
			break;
		}
		dyn += 1;
	}

	/*
	 * Fix for RISC-V (and potentially other arches): validate that dynsym
	 * and dynstr point to accessible memory. On some platforms, the glibc
	 * dynamic linker does not relocate DT_STRTAB/DT_SYMTAB values in the
	 * .dynamic section in-place. They remain as file-relative VMAs pointing
	 * to low, unmapped addresses. Detect this via msync and add the
	 * library's load bias (l_addr) to get the runtime address.
	 */
	if (dynsym && msync((void *)((unsigned long)dynsym & ~((unsigned long)getpagesize()-1)), getpagesize(), 0) != 0) {
		if (wsh->opt_verbose) {
			printf("    * parse_dyn: dynsym %p not mapped, adding l_addr=0x%lx\n",
			       (void*)dynsym, (unsigned long)map->l_addr);
		}
		dynsym = (Elf_Sym *)((unsigned long)dynsym + map->l_addr);
		if (dynstr) {
			dynstr = (char *)((unsigned long)dynstr + map->l_addr);
		}
	}

	scan_syms(dynstr, dynsym, dynstrsz, map->l_name, 0);
}

#ifndef __GLIBC__
static int sym_callback(struct dl_phdr_info *info, size_t size, void *data)
{

#ifdef __ANDROID__
    /* Bionic's dynamic linker cannot be reopened as a DSO. */
    if (info->dlpi_name) {
        const char *name = strrchr(info->dlpi_name, '/');
        name = name ? name + 1 : info->dlpi_name;

        if (strcmp(name, "linker") == 0 ||
            strcmp(name, "linker64") == 0 ||
            strcmp(name, "[vdso]") == 0) {
            fprintf(stderr, "DEBUG: skipping Android special ELF module: %s\n", name);
            return 0;
        }
    }
#endif

    const char *libname = info->dlpi_name;
    
    // Handle musl's behavior where main program has empty/short name
    if ((!libname) || (strlen(libname) < 2)) {
        if (info->dlpi_addr != 0) {
            // This is likely the main program on musl
            libname = wsh->selflib ? wsh->selflib : "/proc/self/exe";
            if (wsh->opt_verbose) {
                printf("  * Adjusted empty libname to: %s\n", libname);
            }
        } else {
            if (wsh->opt_verbose) {
                printf("  * Skipping: empty name and zero addr\n");
            }
            return 0; // Skip only if it's truly empty and addr is 0
        }
    }
    
    // FIX: Skip processing our own binary to avoid "Resource busy" error
    if (wsh->selflib && libname && !strcmp(libname, wsh->selflib)) {
        if (wsh->opt_verbose) {
            printf("  * Skipping self-processing: %s\n", libname);
        }
        return 0; // Continue iteration but skip ourselves
    }
    
    // Also skip if it looks like wsh
    if (libname && (strstr(libname, "/wsh") || !strcmp(libname, "wsh"))) {
        if (wsh->opt_verbose) {
            printf("  * Skipping wsh binary: %s\n", libname);
        }
        return 0;
    }

    if (wsh->opt_verbose) {
        printf("  * sym_callback: processing %s (base: %p, phnum: %d)\n", 
               libname, (void*)info->dlpi_addr, info->dlpi_phnum);
    }
    
    // Find PT_DYNAMIC segment
    Elf_Dyn *dyn = NULL;
    for (int j = 0; j < info->dlpi_phnum; j++) {
        if (info->dlpi_phdr[j].p_type == PT_DYNAMIC) {
            dyn = (Elf_Dyn *) (info->dlpi_addr + info->dlpi_phdr[j].p_vaddr);
            break;
        }
    }
    
    if (!dyn) {
        if (wsh->opt_verbose) {
            printf("    * No PT_DYNAMIC segment found in %s\n", libname);
        }
        return 0; // Continue iteration
    }
    
    // Parse dynamic section to find symbol table info
    char *dynstr = NULL;
    Elf_Sym *dynsym = NULL;
    unsigned int dynstrsz = 0;
    Elf_Word *hash = NULL;
    Elf_Word *gnu_hash = NULL;
    unsigned int nsym = 0;
    
    // Parse dynamic tags
    Elf_Dyn *dyn_iter = dyn;
    for (; dyn_iter->d_tag != DT_NULL; dyn_iter++) {
        switch (dyn_iter->d_tag) {
            case DT_STRTAB:
                dynstr = (char *) (info->dlpi_addr + dyn_iter->d_un.d_ptr);
                break;
            case DT_SYMTAB:
                dynsym = (Elf_Sym *) (info->dlpi_addr + dyn_iter->d_un.d_ptr);
                break;
            case DT_STRSZ:
                dynstrsz = dyn_iter->d_un.d_val;
                break;
            case DT_HASH:
                hash = (Elf_Word *) (info->dlpi_addr + dyn_iter->d_un.d_ptr);
                break;
            case DT_GNU_HASH:
                gnu_hash = (Elf_Word *) (info->dlpi_addr + dyn_iter->d_un.d_ptr);
                break;
        }
    }
    
    // Calculate number of symbols
    if (hash) {
        // Traditional SysV hash table
        nsym = hash[1]; // nchain = number of symbols
        if (wsh->opt_verbose) {
            printf("    * Using SysV hash: nsym=%u\n", nsym);
        }
    } else if (gnu_hash && dynsym && dynstr) {
        // GNU hash table - more complex calculation
        /*
         * GNU hash table format:
         * uint32_t nbuckets
         * uint32_t symoffset  (index of first symbol in hash table)
         * uint32_t bloom_size
         * uint32_t bloom_shift
         * uint64_t bloom[bloom_size]
         * uint32_t buckets[nbuckets]
         * uint32_t chain[]
         */
        
        uint32_t nbuckets = gnu_hash[0];
        uint32_t symoffset = gnu_hash[1];
        uint32_t bloom_size = gnu_hash[2];
        
        // Bounds checking
        if (nbuckets > 0 && nbuckets < 100000 && symoffset < 100000 && bloom_size < 10000) {
            // Find the highest symbol index by scanning buckets
            uint32_t *buckets = &gnu_hash[4 + bloom_size * 2]; // Skip bloom filter
            uint32_t *chains = &buckets[nbuckets];
            
            uint32_t max_sym_idx = symoffset;
            
            for (uint32_t i = 0; i < nbuckets; i++) {
                if (buckets[i] != 0 && buckets[i] >= symoffset) {
                    uint32_t chain_idx = buckets[i];
                    
                    // Follow the chain to find the last symbol
                    while (chain_idx >= symoffset && chain_idx < 100000) { // Sanity check
                        if (chain_idx > max_sym_idx) {
                            max_sym_idx = chain_idx;
                        }
                        
                        // Check if this is the last symbol in the chain
                        uint32_t chain_val = chains[chain_idx - symoffset];
                        if (chain_val & 1) {
                            break; // Last symbol in chain
                        }
                        chain_idx++;
                    }
                }
            }
            
            nsym = max_sym_idx + 1;
            
            if (wsh->opt_verbose) {
                printf("    * GNU hash: nbuckets=%u, symoffset=%u, bloom_size=%u, max_sym_idx=%u, nsym=%u\n",
                       nbuckets, symoffset, bloom_size, max_sym_idx, nsym);
            }
        } else {
            // Invalid GNU hash, try fallback
            nsym = 0;
            if (wsh->opt_verbose) {
                printf("    * Invalid GNU hash parameters, using fallback\n");
            }
        }
    }
    
    // Fallback calculation if we couldn't get nsym from hash tables
    if (nsym == 0 && dynsym && dynstr) {
        // Try to calculate from available info
        // Look for the next section after dynsym to estimate size
        char *dynsym_end = dynstr;  // String table usually follows symbol table
        
        if (dynsym_end > (char*)dynsym) {
            size_t dynsym_size = dynsym_end - (char*)dynsym;
            nsym = dynsym_size / sizeof(Elf_Sym);
        } else {
            // Last resort: use string table size as rough estimate
            nsym = dynstrsz / 20; // Very rough estimate (avg symbol name length)
        }
        
        if (wsh->opt_verbose) {
            printf("    * Fallback calculation: dynsym=%p, dynstr=%p, estimated nsym=%u\n",
                   dynsym, dynstr, nsym);
        }
    }
    
    // Debug output
    if (wsh->opt_verbose) {
        printf("    * dynstr: %p, dynsym: %p, dynstrsz: %u, nsym: %u\n", 
               dynstr, dynsym, dynstrsz, nsym);
        printf("    * hash: %p, gnu_hash: %p\n", hash, gnu_hash);
    }
    
    // Validate we have what we need and the values are reasonable
    if (dynstr && dynsym && dynstrsz > 0 && nsym > 0 && nsym < 1000000) {
        if (wsh->opt_verbose) {
            printf("  * Parsing symbols from %s (base: %p, symbols: %u)\n", 
                   libname, (void*)info->dlpi_addr, nsym);
        }
#if defined(__NetBSD__) || (defined(__OpenBSD__) && defined(__mips__))
        wsh_scan_base = (unsigned long int) info->dlpi_addr;
#endif
        scan_syms(dynstr, dynsym, dynstrsz, (char *) libname, nsym);
    } else {
        if (wsh->opt_verbose) {
            printf("  * Skipping %s - invalid symbol info (dynstr:%p dynsym:%p dynstrsz:%u nsym:%u)\n",
                   libname, dynstr, dynsym, dynstrsz, nsym);
        }
    }
    
    // Always return 0 to continue iteration
    return 0;
}
#endif

#ifdef __GLIBC__
int parse_link_map_dyn(struct link_map *map)
{
	if (!map) {
		if ((!wsh->opt_quiet)&&(!wsh->userland_loaded)) {
			fprintf(stderr, "WARNING: No binary loaded in memory. Try loadbin(). For help type help(\"loadbin\").\n");
		}
		return -1;
	}

	// go to first in linked list...
	while ((map) && (map->l_prev)) {
		map = map->l_prev;
	}

	// skip first entries in an attempt to not display the libs we load for ourselves...
	if(!wsh->opt_appear){
		if (map->l_next) {	// Leave libdl.so apparent in verbose mode
			map = map->l_next;
		}
		if (map->l_next) {	// expose ourselved
			map = map->l_next;
		}
	}

	while (map) {
		parse_dyn(map);
		map = map->l_next;
	}

	return 0;
}
#else
int parse_link_map_dyn(struct link_map *map) {
    if (wsh->opt_verbose) {
        printf("  * parse_link_map_dyn (musl): processing loaded modules\n");
    }

    // Portable: Use dl_iterate_phdr to parse symbols from all loaded modules
    dl_iterate_phdr(sym_callback, NULL);
    return 0;
}
#endif

/**
* Parse an ELF file's .symtab from disk and merge its data objects (and,
* when requested, functions) into wsh->symbols. This recovers names that are
* NOT in the runtime .dynsym -- file-local / static / hidden globals -- which
* the dynamic linker never maps, so globals_show()/globals_reify()/
* prototypes_c() can name them on a non-stripped (or de-stripped) binary.
*
* 'base' is the object's load bias (dlpi_addr); for ET_DYN the runtime address
* is base + st_value, for ET_EXEC it is st_value as-is. Returns the number of
* symbols added. By default only STT_OBJECT is added: pulling every local
* STT_FUNC would bloat the symbol list and slow symbol_from_addr() on the
* signal hot path, so functions are added only when want_funcs is set.
*/
static int load_symtab_file(const char *path, unsigned long int base, int want_funcs)
{
	int fd = -1, added = 0;
	struct stat st;
	unsigned char *map = MAP_FAILED;
	Elf_Ehdr *eh = 0;
	Elf_Shdr *sh = 0;
	unsigned int i = 0;

	if (!path || !*path) { return 0; }
	fd = open(path, O_RDONLY);
	if (fd < 0) { return 0; }
	if (fstat(fd, &st) != 0 || (size_t)st.st_size < sizeof(Elf_Ehdr)) { close(fd); return 0; }
	map = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (map == MAP_FAILED) { return 0; }

	eh = (Elf_Ehdr *)map;
	if (memcmp(eh->e_ident, ELFMAG, SELFMAG)) { goto done; }		// not ELF
	if (eh->e_ident[EI_CLASS] != ELFCLASS) { goto done; }			// wrong class
	if (!eh->e_shoff || !eh->e_shnum) { goto done; }			// no section headers
	if (eh->e_shoff + (size_t)eh->e_shnum * sizeof(Elf_Shdr) > (size_t)st.st_size) { goto done; }

	sh = (Elf_Shdr *)(map + eh->e_shoff);

	for (i = 0; i < eh->e_shnum; i++) {
		if (sh[i].sh_type != SHT_SYMTAB) { continue; }			// only .symtab (not .dynsym)
		if (sh[i].sh_link >= eh->e_shnum || !sh[i].sh_entsize) { continue; }

		Elf_Shdr *symsh = &sh[i];
		Elf_Shdr *strsh = &sh[symsh->sh_link];
		if (symsh->sh_offset + symsh->sh_size > (size_t)st.st_size) { continue; }
		if (strsh->sh_offset + strsh->sh_size > (size_t)st.st_size) { continue; }

		char *strtab = (char *)(map + strsh->sh_offset);
		unsigned long int strsz = strsh->sh_size;
		Elf_Sym *syms = (Elf_Sym *)(map + symsh->sh_offset);
		unsigned int n = symsh->sh_size / symsh->sh_entsize;
		unsigned int j = 0;

		for (j = 0; j < n; j++) {
			Elf_Sym *y = &syms[j];
			int t = ELF_ST_TYPE(y->st_info);

			if (t != STT_OBJECT && !(want_funcs && t == STT_FUNC)) { continue; }
			if (y->st_shndx == SHN_UNDEF) { continue; }		// imported, no definition here
			if (y->st_name >= strsz) { continue; }
			char *name = strtab + y->st_name;
			if (!name || !*name) { continue; }

			unsigned long int runtime = (eh->e_type == ET_DYN) ? base + y->st_value : y->st_value;
			char *htype = (t == STT_OBJECT) ? "Object" : "Function";
			char *hbind = symbol_tobind(ELF_ST_BIND(y->st_info));

			add_symbol(name, (char *)path, htype, hbind, y->st_value, y->st_size, runtime);
			added++;
		}
	}

done:
	munmap(map, st.st_size);
	return added;
}

// Filter + counter carried through dl_iterate_phdr for .symtab loading.
struct symtab_filter { const char *lib; int want_funcs; int count; };

static int symtab_file_callback(struct dl_phdr_info *info, size_t size, void *data)
{
	struct symtab_filter *f = (struct symtab_filter *)data;
	(void)size;

	if (!info->dlpi_name || !*info->dlpi_name) { return 0; }	// main exe / anon: no file name
	if (f && f->lib && !strstr(info->dlpi_name, f->lib)) { return 0; }

	int n = load_symtab_file(info->dlpi_name, (unsigned long int)info->dlpi_addr, f ? f->want_funcs : 0);
	if (f) { f->count += n; }
	return 0;
}

/**
* Merge .symtab symbols of loaded objects into the symbol table.
*
* Usage from lua:
*   load_symtab()            -- data objects of every loaded object with a .symtab
*   load_symtab("libfoo")    -- restrict to objects whose path matches
*   load_symtab("libfoo", 1) -- also include local functions (default: objects only)
*
* rescan() does this automatically for the loaded target, so a de-stripped
* binary names its local globals without an explicit call; use this to pull in
* additional objects or local functions.
*/
static int load_symtab(lua_State * L)
{
	struct symtab_filter f = { 0, 0, 0 };

	if (lua_isstring(L, 1)) { f.lib = luaL_checkstring(L, 1); }
	if (lua_isnumber(L, 2)) { f.want_funcs = (int)lua_tointeger(L, 2); }

	dl_iterate_phdr(symtab_file_callback, &f);

	printf(" -- Loaded %d .symtab symbol(s)%s%s\n",
		f.count, f.lib ? " from " : "", f.lib ? f.lib : " (all objects)");

	lua_pushinteger(L, f.count);
	return 1;
}

/**
* Merge the loaded target's on-disk .symtab (file-local globals). Called from
* every symbol-scan path -- rescan() for loadbin(), and wsh_run() for a
* command-line "wsh <binary>" load -- so a de-stripped target names its local
* globals however it was loaded. Scoped to the target to keep the symbol list
* and symbol_from_addr() lean; stripped targets have no .symtab and are
* skipped cheaply.
*/
static void load_target_symtab(void)
{
	if (wsh->globals_target_lib) {
		struct symtab_filter sf = { wsh->globals_target_lib, 0, 0 };
		dl_iterate_phdr(symtab_file_callback, &sf);
		if (wsh->opt_verbose && sf.count) {
			printf("  * merged %d .symtab object(s) for %s\n", sf.count, wsh->globals_target_lib);
		}
	}
}

/**
* Execute internal lua buffer
*/
int exec_luabuff(void)
{
	char *buff = 0;
	unsigned int n = 0;
	char line[4096];

	int err = 0;

	if(wsh->luabuffsz == 0){ return 0; }


	/**
	* Load buffer in lua
	*/
	if ((err = luaL_loadbuffer(wsh->L, wsh->luabuff, strlen(wsh->luabuff), "=Wsh internal lua buffer")) != 0) {
		if (wsh->opt_verbose) {
			printf("WARNING: Wsh internal lua initialization (%s): %s\n", lua_strerror(err), lua_tostring(wsh->L, -1));
		}
		//
		// Run line by line instead...
		//
		memset(line, 0x00, 4096);

		buff = wsh->luabuff;
		while (sscanf(buff, "%[^\n]\n%n", line, &n) == 1) {		    
			if ((err = luaL_loadbuffer(wsh->L, line, strlen(line), "=Wsh internal lua buffer")) != 0) {
				goto skipthisone;
			}
		    
	    		if(lua_pcall(wsh->L, 0, 0, 0)){
				fprintf(stderr, "WARNING: lua_pcall() failed with %s\n",lua_tostring(wsh->L, -1));
			}
skipthisone:
			buff += n;            
			memset(line, 0x00, 4096);
		}

		free(wsh->luabuff);
		wsh->luabuff = 0;
		wsh->luabuffsz = 0;

		return 0;
	}

	/**
	* Execute buffer
	*/
	if(lua_pcall(wsh->L, 0, 0, 0)){
		fprintf(stderr, "WARNING: lua_pcall() failed with %s\n",lua_tostring(wsh->L, -1));
	}

	/**
	* Release internal lua buffer
	*/
	free(wsh->luabuff);
	wsh->luabuff = 0;
	wsh->luabuffsz = 0;

	return 0;
}

void parse_link_vdso(void)
{
	// add extra vdso
	struct link_map *vdso = 0;
	vdso = dlopen(EXTRA_VDSO, wsh->opt_global ? RTLD_NOW | RTLD_GLOBAL : RTLD_NOW);
	if(wsh->opt_verbose){ printf(" -- Adding extra (arch specific) vdso library: %s at %p\n", EXTRA_VDSO, vdso); }
	parse_link_map_dyn(vdso);
}

/**
* Rescan address space
*/
void rescan(void)
{
    if (wsh->opt_verbose) {
        printf("  * rescan() called\n");
    }
    
    reload_elfs();

    empty_symbols();
    wsh->opt_rescan = 1;
    
    if (wsh->opt_verbose) {
        printf("  * About to call parse_link_map_dyn\n");
    }
    
    parse_link_map_dyn(wsh->mainhandle);
    parse_link_vdso();

    // After the runtime .dynsym pass, merge the loaded target's on-disk
    // .symtab so its file-local / non-exported globals get names too.
    load_target_symtab();

    wsh->opt_rescan = 0;
    exec_luabuff();
    
    if (wsh->opt_verbose) {
        printf("  * rescan() complete\n");
    }
}


/**
* Display content of /proc/self/maps
*/
int print_procmap(unsigned int pid)
{
	char path[100];
	int n = 0;
	int fd = 0;
	char *buff = 0;

	memset(path, 0x00, sizeof(path));
	snprintf(path, 99, "/proc/%u/maps", pid);
	buff = calloc(1, 4096);
	fd = open(path, O_RDONLY);
	if(fd < 0){ printf("ERROR: open %s : %s\n", path, strerror(errno)); return -1; }

	while ((n = read(fd, buff, 4096)) > 0){
		write(1, buff, n);
		memset(buff, 0x00, 4096);
	}
	free(buff);
	close(fd);

	return 0;
}

int procmap_lua(void)
{
	return print_procmap(getpid());
}

int execlib(lua_State * L)
{
#ifdef __linux__
//	int ret = 0;
	int child = 0;
	int status = 0;
	int pid = 0;
	siginfo_t si;

	child = fork();
	if (child == 0) {	// child
		ptrace(PTRACE_TRACEME, 0, 0, 0);

//		ret = libcall(L);
		libcall(L);
		_Exit(EXIT_SUCCESS);
	} else if (child == -1) {
		fprintf(stderr, "ERROR: fork() : %s\n", strerror(errno));
		_Exit(EXIT_FAILURE);
	} else {		// parent
		ptrace(PTRACE_SETOPTIONS, child, 0, PTRACE_O_TRACEFORK | PTRACE_O_TRACEVFORK | PTRACE_O_TRACECLONE | PTRACE_O_TRACEEXEC | PTRACE_O_TRACEVFORKDONE | PTRACE_O_TRACEEXIT);

		while (1) {
			if (waitpid(-1, &status, __WALL) == -1) {
				printf(" [*] traced process exited with status %d\n", WEXITSTATUS(status));
				_Exit(EXIT_FAILURE);
			}
			if (WIFSTOPPED(status)) {
				pid = child;	// save child's pid
				if (ptrace(PTRACE_CONT, child, 0, 0) == -1) {
					fprintf(stderr, "ERROR: ptrace() : %s\n", strerror(errno));
					_Exit(EXIT_FAILURE);
				}
				// check return signal/error code
				ptrace(PTRACE_GETSIGINFO, pid, NULL, &si);
				if (si.si_signo || si.si_errno || si.si_code) {
					printf("[*] Child stopped with signal: %i" " errno: %i code: %i\n", si.si_signo, si.si_errno, si.si_code);
					break;
				}
			}
		}
	}

	return 0;
#else
	/* ptrace self-tracing uses the Linux PTRACE_* API / PTRACE_O_* options,
	 * which have no portable equivalent (BSD/Solaris use a different PT_* model).
	 * The SAL oracle survives faults in the tested function via the SIGSEGV/
	 * SIGBUS handler + sigsetjmp in libcall(), so on non-Linux we run the call
	 * directly, without the ptrace wrapper. */
	return libcall(L);
#endif
}

int traceback(lua_State * L)
{
	lua_getglobal(L, "debug");
	lua_getfield(L, -1, "traceback");
	lua_pushvalue(L, 1);
	lua_pushinteger(L, 2);
	lua_call(L, 2, 1);
	printf("%s\n", lua_tostring(L, -1));

	return 1;
}

void print_backtrace(void)
{
	void *traceptrs[100];
	char **funcnames = 0;
	size_t count = 0;
	unsigned int i = 0;
	char *p = 0;

	count = backtrace(traceptrs, 100);
	funcnames = backtrace_symbols(traceptrs, count);
	if (count > SKIP_BOTTOM) {
		count -= SKIP_BOTTOM;
	}
	for (i = SKIP_INIT; i < count; i++) {
		// truncate at first space
		p = strchr(funcnames[i], 0x20);
		if (p) {
			p[0] = 0x00;
		}
		printf("\t%p    %s\n", traceptrs[i], funcnames[i]);
	}
	free(funcnames);
}

char *sicodetoname(int code)
{
	return "Unknown";
}

char *signaltoname(int signal)
{
	unsigned int i;
	for (i = 0; i < sizeof(signames) / sizeof(signame_t); i++) {
		if (signames[i].signal == signal) {
			return signames[i].name;
		}
	}

	return "Unknown Signal";
}


/*
 * The asm blocks below switch the assembler to Intel syntax. On Linux/x86_64
 * wsh is built with -masm=intel, so the compiler's own output is Intel syntax
 * and the switch must NOT be undone: resetting to AT&T breaks every following
 * instruction. Solaris builds without -masm=intel (uname -m is i86pc) and does
 * need the reset.
 */
#ifdef __sun
#define ASM_SYNTAX_RESET ".att_syntax prefix;"
#else
#define ASM_SYNTAX_RESET ""
#endif

inline void unset_align_flag(void)
{
#ifdef __amd64__
	// Unset Align flag
	asm(".intel_syntax noprefix;"
		"pushf;"
		"pop rax;"
		"xor rax, 0x40000;"
		"push rax;"
		"popf;"
		ASM_SYNTAX_RESET
	);
#endif
}


inline void set_align_flag(void)
{
#ifdef __amd64__
	// Set Align flag
	asm(".intel_syntax noprefix;"
		"pushf;"
		"pop rax;"
		"or rax, 0x40000;"
		"push rax;"
		"popf;"
		ASM_SYNTAX_RESET
	);
#endif
}

inline void unset_trace_flag(void)
{
#ifdef __amd64__
	// Unset trace flag
	asm(".intel_syntax noprefix;"
		"pushf;"
		"pop rax;"
		"xor rax, 0x100;"
		"push rax;"
		"popf;"
		ASM_SYNTAX_RESET
	);
#endif
}


inline void set_trace_flag(void)
{
#ifdef __amd64__
	// Set Trace flag
	asm(".intel_syntax noprefix;"
		"pushf;"
		"pop rax;"
		"or rax, 0x100;"
		"push rax;"
		"popf;"
		ASM_SYNTAX_RESET
	);
#endif
}

/**
* Set affinity of a thread to a given CPU
*/
void affinity(int procnum)
{
#if defined(__linux__) || defined(__FreeBSD__)
	cpu_set_t set;

	CPU_ZERO(&set);
	CPU_SET(procnum, &set);

        if (sched_setaffinity(getpid(), sizeof(set), &set) == -1){
		fprintf(stderr, "ERROR: sched_setaffinity(%u): %s\n", procnum, strerror(errno));
	}
#else
	(void)procnum;		/* no portable CPU-affinity API (e.g. OpenBSD) */
#endif
}

/**
* Enable Branch Tracing
*/
void btr_enable(int procnum)
{
	char cpupath[200];
	uint64_t data = 0x02;
	int fd = 0, ret = 0;

	memset(cpupath, 0x00, 200);
	snprintf(cpupath, 199, "/dev/cpu/%d/msr", procnum);
	fd = open(cpupath, O_WRONLY);
	if(fd <= 0){ fprintf(stderr, "ERROR: open(%s): %s\n", cpupath,strerror(errno)); return; }
	ret = lseek(fd, 0x00, SEEK_SET);
	if(ret != 0x00){ fprintf(stderr, "ERROR: lseek(): %s\n", strerror(errno)); return; }
	ret = pwrite(fd, &data, sizeof(data), 0x1d9);
	if(ret != sizeof(data)){ fprintf(stderr, "ERROR: write(): %s\n", strerror(errno)); return; }
	ret = close(fd);
	if(ret != 0){ fprintf(stderr, "ERROR: close(): %s\n", strerror(errno)); return; }
}

/**
* Disable Branch Tracing
*/
void btr_disable(int procnum)
{
	char cpupath[200];
	uint64_t data = 0x00;
	int fd = 0, ret = 0;

	memset(cpupath, 0x00, 200);
	snprintf(cpupath, 199, "/dev/cpu/%d/msr", procnum);
	fd = open(cpupath, O_WRONLY);
	if(fd <= 0){ fprintf(stderr, "ERROR: open(%s): %s\n", cpupath,strerror(errno)); return; }
	ret = lseek(fd, 0x00, SEEK_SET);
	if(ret != 0x00){ fprintf(stderr, "ERROR: lseek(): %s\n", strerror(errno)); return; }
	ret = pwrite(fd, &data, sizeof(data), 0x1d9);
	if(ret != sizeof(data)){ fprintf(stderr, "ERROR: write(): %s\n", strerror(errno)); return; }
	ret = close(fd);
	if(ret != 0){ fprintf(stderr, "ERROR: close(): %s\n", strerror(errno)); return; }
}


inline void set_branch_flag(void)
{
	// set affinity to processor MY_CPU
	affinity(MY_CPU);

	// enable Branch Tracing (BTR) via msr on processor MY_CPU
	btr_enable(MY_CPU);
}

inline void unset_branch_flag(void)
{

	// disable btranch tracing
	btr_disable(MY_CPU);
}

/**
* SIGBUS handler
*/
void bushandler(int signal, siginfo_t * s, void *ptr)
{
	ucontext_t *u = (ucontext_t *) ptr;

	unset_align_flag();
/*
//
// The faulty address is NOT passed on to the user via si->si_addr :
//
//http://lxr.free-electrons.com/source/arch/x86/kernel/traps.c#L217
//
//

	unsigned int fault = 0;
	char *hfault = "";

	if (u->uc_mcontext.gregs[REG_ERR] & 0x2) {
		fault = FAULT_WRITE;	// Write fault
		hfault = "WRITE";
	} else if (s->si_addr == u->uc_mcontext.gregs[REG_RIP]) {
		fault = FAULT_EXEC;	// Exec fault
		hfault = "EXEC";
	} else {
		fault = FAULT_READ;	// Read fault
		hfault = "READ";
	}

	printf(" -- SIGBUS: %llx\t%llx:%s\n", u->uc_mcontext.gregs[REG_RIP], s->si_addr, hfault);
*/

#if (defined(__i386__) || defined(__amd64__)) && defined(__linux__)
	if(wsh->trace_unaligned){
		if(wsh->opt_verbosetrace){
			symbols_t *s = symbol_from_addr(u->uc_mcontext.gregs[REG_RIP]);
			if(s){
				fprintf(stderr, " -- SIGBUS[%03u] %llx\t%s()+%llu\t%s\n", wsh->sigbus_count+1, u->uc_mcontext.gregs[REG_RIP], s->symbol, u->uc_mcontext.gregs[REG_RIP] - s->addr, s->libname);
			}else{
				fprintf(stderr, " -- SIGBUS[%03u] %llx\n", wsh->sigbus_count+1, u->uc_mcontext.gregs[REG_RIP]);
			}
		}

		wsh->sigbus_count++;

		wsh->sigbus_hash = (wsh->sigbus_hash >> 2) ^ (~u->uc_mcontext.gregs[REG_RIP]);

		u->uc_mcontext.gregs[REG_EFL] ^= 0x40000;	// Unset Align flag
		u->uc_mcontext.gregs[REG_EFL]|= 0x100;		// Set Trace flag
	}
#endif
}


void alarmhandler(int signal, siginfo_t * s, void *u)
{
	// Only a call that is actually running can time out. A stale alarm
	// (outside the call, e.g. during post-processing) is ignored instead of
	// longjmp'ing back into libcall() and restarting its post-processing.
	if (!wsh_in_call) {
		return;
	}
	wsh_in_call = 0;

	write(1, BLUE, strlen(BLUE));
	write(1, "\n[SIGALRM]\tTimeout",18);
	write(1, NORMAL, strlen(NORMAL));
	write(1, "\n", 1);
	errno = ECANCELED;
	// No re-arm: alarm(1) here kept firing during the (slow) post-processing.
	longjmp(wsh->longjmp_ptr, 1);
}

/**
* Leave a signal handler for a recovery point that still exists: the running
* libcall() if any, else the shell loop, else exit. After SIGABRT outside a call
* the heap is damaged or its lock is held, so the shell cannot be resumed.
* Async-signal-safe.
*/
static void __attribute__((noreturn)) wsh_recover(int signal)
{
	static const char msg[] = "\n[WSH] fatal signal outside of a library call, cannot recover: exiting\n";

	if (wsh_jmp_ok) {
		longjmp(wsh->longjmp_ptr, 1);
	}
	if ((signal != SIGABRT) && wsh_jmp_high_ok) {
		longjmp(wsh->longjmp_ptr_high, 1);
	}
	if (wsh_tty_saved) {	// the prompt puts the terminal in raw mode
		tcsetattr(STDIN_FILENO, TCSANOW, &wsh_tty);
	}
	write(STDERR_FILENO, msg, sizeof(msg) - 1);
	_Exit(EXIT_FAILURE);
}

void inthandler(int signal, siginfo_t * s, void *u)
{
	write(1, MAGENTA, strlen(MAGENTA));
	write(1, "\n[SIGINT]\tInterrupted",21);
	write(1, NORMAL, strlen(NORMAL));
	write(1, "\n", 1);
	errno = ECANCELED;
	if(wsh->interrupted++ < 2){
		wsh_in_call = 0;
		alarm(0);				// was alarm(1): re-armed the timeout loop
		wsh_recover(signal);			// Soft interrupt
	}else{
		alarm(0);
		longjmp(wsh->longjmp_ptr_high, 1);	// Hard interrupt
	}
}

int mk_backtrace(void)
{
	void *bt[20];
	int bt_size;
	char **bt_syms;
	int i;

	bt_size = backtrace(bt, 20);
	bt_syms = backtrace_symbols(bt, bt_size);

	for (i = 2; i < bt_size; i++) {
		write(1, "    ", 4);
		write(1, bt_syms[i], strlen(bt_syms[i]));
		write(1, "\n", 1);
	}
	free(bt_syms);

	return 0;
}

/**
* generic function to restore from exit()
*/
void restore_exit(void)
{
	errno = ECANCELED;
	longjmp(wsh->longjmp_ptr, 1);
}

void exit_group(int status)
{
	fprintf(stderr, " + Called exit_group(%d), restoring...\n", status);
	restore_exit();
}

int printarg(unsigned long int val)
{
	if(msync(val &~0xfff,4096,0) == 0){ // Mapped
		int nlen = 0, noflag = 0, k = 0;
		char *ptrx = 0;
		noflag = 0;
		ptrx = val;
		nlen = strnlen(ptrx, 4096 - ((unsigned long int)ptrx & ~0xfff));
		if(nlen){
			for(k=0;k<nlen;k++){ if(!isprint(ptrx[k] & 0xff)){ /*printf(" not printable: ptrx[k] = %02x\n", ptrx[k] & 0xff);*/ ;noflag = 1; }; }
		}
		if(!noflag){
			fprintf(stderr,"\"%s\"", ptrx);
		}else{
			fprintf(stderr,"0x%lx", val);
		}
	}else{
		fprintf(stderr,"0x%lx", val);
	}

	return 0;
}

// Cached page size for signal handlers — they cannot call sysconf()
// when libc .data is PROT_NONE.  Set once in globals_protect_sections().
static unsigned long globals_cached_pagesize = 0;

void traphandler(int signal, siginfo_t * s, void *ptr)
{
	unsigned int i = 0;
	char *ptrd = 0x00;
	ucontext_t *u = 0;
	char *hfault = 0;
	char *signame = 0;

	u = (ucontext_t *) ptr;

	if(wsh->trace_singlebranch){	// Stop tracing ourselves
		unset_branch_flag();
//		u->uc_mcontext.gregs[REG_EFL] ^= 0x100;		// Set Trace flag
	}

#if (defined(__i386__) || defined(__amd64__)) && defined(__linux__)
	/**
	* Search corresponding Breakpoint
	*/
	for (i = 0; i < wsh->bp_num; i++) {
		if (wsh->bp_array[i].ptr == (char*)(u->uc_mcontext.gregs[REG_RIP] - 1)) {
			printf(" ** EXECUTED BREAKPOINT[%u] at %llx	weight:%u	<", i + 1, u->uc_mcontext.gregs[REG_RIP] - 1, wsh->bp_array[i].weight);
			info_function(u->uc_mcontext.gregs[REG_RIP] - 1);
			ptrd = u->uc_mcontext.gregs[REG_RIP] - 1;
			ptrd[0] = wsh->bp_array[i].backup;
			wsh->bp_points += wsh->bp_array[i].weight;

			// Update bp_points
			lua_pushnumber(wsh->L, wsh->bp_points);
			lua_setglobal(wsh->L, "bp_points");

		}
	}

	if (ptrd) {
		/**
		* This is a breakpoint
		*/

		printf(" ** Restoring execution from  %p\n", ptrd);
		u->uc_mcontext.gregs[REG_RIP]--;	// TODO : decrease by full instruction size

	} else if(wsh->trace_singlebranch) {
		/**
		* We are single branching
		*/

		if((u->uc_mcontext.gregs[REG_RIP] & ~0xffffff) != ((long long int)traphandler & ~0xffffff)){	// Make sure we are not tracing ourselves
			if(wsh->opt_verbosetrace){
				symbols_t *s = symbol_from_addr(u->uc_mcontext.gregs[REG_RIP]);
				if((s)&&(u->uc_mcontext.gregs[REG_RIP] == (long long int)s->addr)){
					fprintf(stderr, " -- Branch[%03d] = 0x%llx\t%s(", wsh->singlebranch_count + 1, u->uc_mcontext.gregs[REG_RIP], s->symbol);
#ifdef DEBUG
#ifdef __amd64__
					printarg(u->uc_mcontext.gregs[REG_RDI]);
					fprintf(stderr, ", ");
					printarg(u->uc_mcontext.gregs[REG_RSI]);
					fprintf(stderr, ", ");
					printarg(u->uc_mcontext.gregs[REG_RDX]);
					fprintf(stderr, ", ");
					printarg(u->uc_mcontext.gregs[REG_RCX]);
					fprintf(stderr, ", ");
					printarg(u->uc_mcontext.gregs[REG_R8]);
					fprintf(stderr, ", ");
					printarg(u->uc_mcontext.gregs[REG_R9]);
#endif
#endif

					fprintf(stderr, ")\t%s\n", s->libname);
				}else if(s){
					fprintf(stderr, " -- Branch[%03d] = 0x%llx\t%s()+%llu\t%s\n", wsh->singlebranch_count + 1, u->uc_mcontext.gregs[REG_RIP], s->symbol,
						u->uc_mcontext.gregs[REG_RIP] - s->addr, s->libname);
				}else{
					fprintf(stderr, " -- Branch[%03d] = 0x%llx\n", wsh->singlebranch_count + 1, u->uc_mcontext.gregs[REG_RIP]);
				}
			}

			wsh->singlebranch_hash = (wsh->singlebranch_hash >> 2) ^ (~u->uc_mcontext.gregs[REG_RIP]);
			wsh->singlebranch_count++;
		}

		set_branch_flag();
		u->uc_mcontext.gregs[REG_EFL] |= 0x100;		// Set Trace flag
		return ;

	} else if(wsh->trace_globals) {
		/**
		* We are tracing global variable accesses.
		* The SIGSEGV handler unprotected a page and set TF.
		* Now re-protect it so the next access faults again.
		*/
		globals_prot_t *gp = NULL, *gtmp = NULL;
		unsigned long int rip_page = u->uc_mcontext.gregs[REG_RIP] & ~0xfffULL;

		DL_FOREACH_SAFE(wsh->globals_prot, gp, gtmp) {
			// Find which protected region's pages were unprotected
			// We re-protect all pages in protected regions
			// (the SIGSEGV handler only unprotected one page at a time)
			unsigned long int pg;
			unsigned long int pgsz = globals_cached_pagesize;
			for (pg = gp->addr; pg < gp->addr + gp->size; pg += pgsz) {
				// Don't protect the page we're currently executing on
				if (pg != rip_page) {
					mprotect((void*)pg, pgsz, PROT_NONE);
				}
			}
		}

		// Clear Trace Flag — we only needed one single-step
		u->uc_mcontext.gregs[REG_EFL] &= ~0x100ULL;
		return;

	} else if(wsh->trace_singlestep) {
		/**
		* We are single stepping
		*/

		if((u->uc_mcontext.gregs[REG_RIP] & ~0xffffff) != ((long long int)traphandler & ~0xffffff)){	// Make sure we are not tracing ourselves
			if(wsh->opt_verbosetrace){
				symbols_t *s = symbol_from_addr(u->uc_mcontext.gregs[REG_RIP]);

				if((s)&&(u->uc_mcontext.gregs[REG_RIP] == (long long int)s->addr)){
					fprintf(stderr, " -- Step[%03d] = 0x%llx\t%s(", wsh->singlebranch_count + 1, u->uc_mcontext.gregs[REG_RIP], s->symbol);
#ifdef DEBUG
#ifdef __amd64__

					printarg(u->uc_mcontext.gregs[REG_RDI]);
					fprintf(stderr, ", ");
					printarg(u->uc_mcontext.gregs[REG_RSI]);
					fprintf(stderr, ", ");
					printarg(u->uc_mcontext.gregs[REG_RDX]);
					fprintf(stderr, ", ");
					printarg(u->uc_mcontext.gregs[REG_RCX]);
					fprintf(stderr, ", ");
					printarg(u->uc_mcontext.gregs[REG_R8]);
					fprintf(stderr, ", ");
					printarg(u->uc_mcontext.gregs[REG_R9]);
#endif
#endif
					fprintf(stderr, ")\t%s\n", s->libname);
				}else if(s){
					fprintf(stderr, " -- Step[%03d] = 0x%llx\t%s()+%llu\t%s\n", wsh->singlestep_count + 1, u->uc_mcontext.gregs[REG_RIP], s->symbol, u->uc_mcontext.gregs[REG_RIP] - s->addr, s->libname);
				}else{
					fprintf(stderr, " -- Step[%03d] = 0x%llx\n", wsh->singlestep_count + 1, u->uc_mcontext.gregs[REG_RIP]);
				}

			}
			wsh->singlestep_count++;
			wsh->singlestep_hash = (wsh->singlestep_hash >> 2) ^ (~u->uc_mcontext.gregs[REG_RIP]);
			u->uc_mcontext.gregs[REG_EFL] |= 0x100;		// Set Trace flag
		}
		return ;
	} else if(wsh->trace_unaligned) {
		/**
		* We are tracing unaligned access via SIGBUS, single step once
		*/
		u->uc_mcontext.gregs[REG_EFL] |= 0x40000;	// Set Align flag
		u->uc_mcontext.gregs[REG_EFL] ^= 0x100;		// Unset Trace flag
		return;
	} else {

		/**
		* This is an unhandled exception : exit
		*/
		{
			unsigned int tf = classify_fault(signal, s, u);
			hfault = (tf == FAULT_WRITE) ? "WRITE" :
			         (tf == FAULT_EXEC)  ? "EXEC"  :
			         (tf == FAULT_READ)  ? "READ"  : "UNKNOWN";
		}
		signame = signaltoname(signal);

		fprintf(stderr, "%s\t(%u)\trip:%llx	%s\t%p\t", signame, signal, u->uc_mcontext.gregs[REG_RIP], hfault, s->si_addr);
		psiginfo(s, "");
		print_backtrace();
		printf(" -- No corresponding breakpoint (among %u), exiting\n", wsh->bp_num);
		_Exit(EXIT_SUCCESS);
	}

#endif
	if (signal) {
		if (!wsh->firstsignal) {
			wsh->firstsignal = signal;
		}
		wsh->totsignals += 1;
	}
}

char *sicode_strerror(int signal, siginfo_t * s)
{
	char *sicode = 0;

	switch (signal) {
	case SIGBUS:
		switch (s->si_code) {
		case BUS_ADRALN:
			sicode = "invalid address alignment";
			break;
		case BUS_ADRERR:
			sicode = "non-existent physical address";
			break;
		case BUS_OBJERR:
			sicode = "object specific hardware error";
			break;
		}
		break;
	case SIGCHLD:
		switch (s->si_code) {
		case CLD_EXITED:
			sicode = "child has exited";
			break;
		case CLD_KILLED:
			sicode = "child was killed";
			break;
		case CLD_DUMPED:
			sicode = "child terminated abnormally";
			break;
		case CLD_TRAPPED:
			sicode = "traced child has trapped";
			break;
		case CLD_STOPPED:
			sicode = "child has stopped";
			break;
		case CLD_CONTINUED:
			sicode = "stopped child has continued";
			break;
		}
		break;
	case SIGILL:
		switch (s->si_code) {
		case ILL_ILLOPC:
			sicode = "illegal opcode";
			break;
		case ILL_ILLOPN:
			sicode = "illegal operand";
			break;
		case ILL_ILLADR:
			sicode = "illegal addressing mode";
			break;
		case ILL_ILLTRP:
			sicode = "illegal trap";
			break;
		case ILL_PRVOPC:
			sicode = "privileged opcode";
			break;
		case ILL_PRVREG:
			sicode = "privileged register";
			break;
		case ILL_COPROC:
			sicode = "coprocessor error";
			break;
		case ILL_BADSTK:
			sicode = "internal stack error";
			break;
		}
		break;
	case SIGFPE:
		switch (s->si_code) {
		case FPE_INTDIV:
			sicode = "integer divide by zero";
			break;
		case FPE_INTOVF:
			sicode = "integer overflow";
			break;
		case FPE_FLTDIV:
			sicode = "floating point divide by zero";
			break;
		case FPE_FLTOVF:
			sicode = "floating point overflow";
			break;
		case FPE_FLTUND:
			sicode = "floating point underflow";
			break;
		case FPE_FLTRES:
			sicode = "floating point inexact result";
			break;
		case FPE_FLTINV:
			sicode = "invalid floating point operation";
			break;
		case FPE_FLTSUB:
			sicode = "subscript out of range";
			break;
		}
		break;
	case SIGSEGV:
		switch (s->si_code) {
		case SEGV_MAPERR:
			sicode = "address not mapped to object";
			break;
		case SEGV_ACCERR:
			sicode = "invalid permissions for mapped object";
			break;
		default:
			sicode = "segmentation fault";
			break;
		}
		break;
	}

	return sicode;
}

/**
* Async-signal-safe formatting helpers for the globals SIGSEGV handler.
* These use ONLY stack memory and basic arithmetic — no libc globals are
* touched, so they remain safe when libc .data/.bss is PROT_NONE.
*/

static inline int _ha_str(char *b, int rem, const char *s)
{
	int i = 0;
	if (!s) { const char *n = "(null)"; while (n[i] && i < rem) { b[i] = n[i]; i++; } return i; }
	while (s[i] && i < rem) { b[i] = s[i]; i++; }
	return i;
}

static inline int _ha_pad(char *b, int rem, const char *s, int width)
{
	int i = _ha_str(b, rem < width ? rem : width, s);
	while (i < width && i < rem) b[i++] = ' ';
	return i;
}

static inline int _ha_hex(char *b, int rem, unsigned long long val)
{
	const char hx[] = "0123456789abcdef";
	if (val == 0 && rem > 0) { b[0] = '0'; return 1; }
	char t[16]; int n = 0;
	while (val && n < 16) { t[n++] = hx[val & 0xf]; val >>= 4; }
	int l = n < rem ? n : rem;
	for (int j = 0; j < l; j++) b[j] = t[n - 1 - j];
	return l;
}

static inline int _ha_dec(char *b, int rem, unsigned long long val)
{
	if (val == 0 && rem > 0) { b[0] = '0'; return 1; }
	char t[20]; int n = 0;
	while (val && n < 20) { t[n++] = '0' + (val % 10); val /= 10; }
	int l = n < rem ? n : rem;
	for (int j = 0; j < l; j++) b[j] = t[n - 1 - j];
	return l;
}

static inline int _ha_dec3(char *b, int rem, unsigned int val)
{
	if (rem < 3) return 0;
	b[0] = '0' + (val / 100) % 10;
	b[1] = '0' + (val / 10) % 10;
	b[2] = '0' + val % 10;
	return 3;
}

/**
* Classify whether the instruction at 'rip' uses an atomic (locked) memory
* access.  Architecture-specific, async-signal-safe (reads only .text bytes).
*
* Returns 1 for atomic accesses:
*   x86_64/i386 : LOCK prefix (0xF0), or XCHG with memory operand
*   AArch64     : Load/Store-exclusive (LDXR/STXR family), LSE atomics (CAS, SWP, LDADD...)
*   ARMv7       : LDREX/STREX family
*
* This lets the globals tracer distinguish mutex operations from plain
* data accesses — a function that brackets its global writes with atomic
* acquire/release is synchronized and likely thread-safe, while one with
* unguarded writes is a candidate race condition.
*/
#if defined(__x86_64__) || defined(__i386__)
static inline int classify_atomic(void *rip_ptr)
{
	unsigned char *b = (unsigned char *)rip_ptr;
	int i;
	for (i = 0; i < 15; i++) {		// x86 insn max 15 bytes
		switch (b[i]) {
		case 0xF0:			// LOCK prefix
			return 1;
		case 0x86: case 0x87:		// XCHG r,r/m — implicit lock when mem operand
			if ((b[i+1] & 0xC0) != 0xC0)	// modrm mod != 11 → memory operand
				return 1;
			return 0;
		/* Skip legacy prefixes — keep scanning for LOCK */
		case 0xF2: case 0xF3:		// REPNE / REP
		case 0x2E: case 0x3E:		// CS / DS segment override
		case 0x26: case 0x36:		// ES / SS segment override
		case 0x64: case 0x65:		// FS / GS segment override
		case 0x66: case 0x67:		// operand-size / address-size override
			continue;
		default:
			if ((b[i] & 0xF0) == 0x40)	// REX prefix (0x40–0x4F)
				continue;
			return 0;		// reached an opcode — not atomic
		}
	}
	return 0;
}
#elif defined(__aarch64__)
static inline int classify_atomic(void *rip_ptr)
{
	uint32_t insn = *(uint32_t *)rip_ptr;

	/* Load/Store-exclusive: size-001000-o2-L-1-Rs-o1-Rt2-Rn-Rt
	 * Top bits [31:30] = size, [29:21] = 001000-0x-x
	 * Mask 0x3F000000, expect 0x08000000 */
	if ((insn & 0x3F000000) == 0x08000000)
		return 1;

	/* LSE atomics (ARMv8.1+): size-111000-A-R-1-Rs-o3-opc-00-Rn-Rt
	 * Covers CAS, CASP, SWP, LDADD, LDCLR, LDEOR, LDSET, SMAX, SMIN, UMAX, UMIN
	 * Mask 0x3B200C00, expect 0x38200000 */
	if ((insn & 0x3B200C00) == 0x38200000)
		return 1;

	return 0;
}
#elif defined(__arm__)
static inline int classify_atomic(void *rip_ptr)
{
	uint32_t insn = *(uint32_t *)rip_ptr;

	/* LDREX variants: cond-00011-0-01-Rn-Rt-1111-1001-1111
	 * STREX variants: cond-00011-0-00-Rn-Rd-1111-1001-Rt
	 * Common mask on bits [27:20] and [7:4] */
	if ((insn & 0x0F800FF0) == 0x01800F90)		// STREX family
		return 1;
	if ((insn & 0x0F900FFF) == 0x01900F9F)		// LDREX family
		return 1;

	return 0;
}
#else
static inline int classify_atomic(void *rip_ptr)
{
	(void)rip_ptr;
	return 0;	// unknown arch — conservatively say not atomic
}
#endif

void sighandler(int signal, siginfo_t * s, void *ptr)
{
	ucontext_t *u = (ucontext_t *) ptr;
	unsigned int fault = 0;
	char *hfault = 0;
	char *signame = 0;
	char *sicode = 0;
	char defsicode[200];
	unsigned int r = 0;
	char *accesscolor = "";

	/**
	* Globals tracing: intercept before longjmp
	* If the fault address is within a protected data section,
	* log the access, mprotect the page +rwx, set TF, and return.
	*
	* The classification (classify_fault) is portable across all
	* architectures.  The single-step re-protection mechanism
	* (setting the x86 Trace Flag) is currently x86-only; on other
	* architectures the page stays unprotected until the next
	* globals_protect_sections() cycle.
	*/
	if (wsh->trace_globals && signal == SIGSEGV && s->si_addr) {
		static volatile int in_globals_handler = 0;
		unsigned long int gaddr = (unsigned long int)s->si_addr;
		globals_prot_t *gp = NULL, *gtmp = NULL, *match = NULL;

		// Attribute the fault to the section that actually owns this address.
		// Several sections (.data/.bss/.rodata) can share one page, so a match
		// on the page-aligned range is ambiguous; prefer the region whose
		// ORIGINAL [orig_addr, orig_addr+orig_size) bounds contain the address.
		DL_FOREACH_SAFE(wsh->globals_prot, gp, gtmp) {
			if (gaddr >= gp->orig_addr && gaddr < gp->orig_addr + gp->orig_size) {
				match = gp;
				break;
			}
		}
		// Fall back to the page-aligned range (address in section padding, or
		// a straddling access) so we still unprotect and make progress.
		if (!match) {
			DL_FOREACH_SAFE(wsh->globals_prot, gp, gtmp) {
				if (gaddr >= gp->addr && gaddr < gp->addr + gp->size) {
					match = gp;
					break;
				}
			}
		}

		if (match) {
			gp = match;

			if (in_globals_handler) {
				// Re-entrant fault (e.g. handler code touched a libc global):
				// just unprotect the page and return — do NOT set TF, because
				// the SIGTRAP handler would re-protect the page while we are
				// still inside the main handler, causing an infinite loop.
				// The page stays unprotected until the next protect_sections().
				unsigned long int page = (unsigned long int)s->si_addr & ~(globals_cached_pagesize - 1);
				mprotect((void*)page, globals_cached_pagesize, PROT_READ | PROT_WRITE | PROT_EXEC);
				return;
			}
			in_globals_handler = 1;
			{

				// Determine access type from error code
				unsigned int gfault;
				int is_got_access = (!strncmp(gp->name, ".got", 4));
				char *got_target_name = NULL;
				unsigned long int got_target_addr = 0;

				if (is_got_access) {
					// GOT/PLT access = inter-function call.
					// Temporarily unprotect to read the GOT slot value,
					// then re-protect (we'll unprotect again below for re-exec).
					unsigned long int page = gaddr & ~(globals_cached_pagesize - 1);
					mprotect((void*)page, globals_cached_pagesize, PROT_READ);
					got_target_addr = *(unsigned long int *)gaddr;
					mprotect((void*)page, globals_cached_pagesize, PROT_NONE);

					// Resolve the GOT slot's target function
					if (got_target_addr) {
						symbols_t *target_sym = symbol_from_addr(got_target_addr);
						if (target_sym) got_target_name = target_sym->symbol;
					}
					gfault = FAULT_CALL;
				} else {
					gfault = classify_fault(signal, s, u);
				}

				// Resolve the faulting data address to a global variable
				// name (NULL when stripped / not an exported object).
				symbols_t *gvar = is_got_access ? NULL : object_from_addr(gaddr);

				// Classify whether the instruction uses an atomic/locked
				// access (LOCK prefix on x86, LDXR/STXR on ARM, etc.).
				// Reads instruction bytes from .text — always r-x, safe here.
				int gatomic = is_got_access ? 0 : classify_atomic((void *)get_fault_pc(u));

				// Log the access
				if (wsh->globals_log && wsh->globals_log_count < GLOBALS_LOG_MAX) {
					global_access_t *entry = &wsh->globals_log[wsh->globals_log_count];
					entry->addr = gaddr;
					entry->rip = get_fault_pc(u);
					entry->fault = gfault;
					entry->is_atomic = gatomic;
					entry->section_name = gp->name;
					entry->libname = gp->libname;
					entry->offset = gaddr - gp->orig_addr;
					entry->var_name = gvar ? gvar->symbol : NULL;
					entry->var_offset = gvar ? (gaddr - gvar->addr) : 0;
					entry->call_target = got_target_name;
					entry->call_target_addr = got_target_addr;
					wsh->globals_log_count++;
				}

				// Rolling hash
				wsh->globals_hash = (wsh->globals_hash >> 2) ^ (~(unsigned long long int)s->si_addr);

				// Print if verbose — fully async-signal-safe: only
				// stack buffers, _ha_* helpers, and write(2).
				if (wsh->opt_verbosetrace) {
					char *gmode = is_got_access ? "C" : gatomic ? "A" : (gfault == FAULT_WRITE) ? "W" : (gfault == FAULT_READ) ? "R" : "X";
					symbols_t *sym = symbol_from_addr(get_fault_pc(u));

					// Name the variable/call target
					char gwhat[256];
					int wp = 0;
					if (is_got_access) {
						// GOT call: show "CALLER -> TARGET"
						if (got_target_name) {
							wp += _ha_str(gwhat + wp, sizeof(gwhat) - wp, "-> ");
							wp += _ha_str(gwhat + wp, sizeof(gwhat) - wp, got_target_name);
						} else if (got_target_addr) {
							wp += _ha_str(gwhat + wp, sizeof(gwhat) - wp, "-> 0x");
							wp += _ha_hex(gwhat + wp, sizeof(gwhat) - wp, got_target_addr);
						} else {
							wp += _ha_str(gwhat + wp, sizeof(gwhat) - wp, "-> (unresolved)");
						}
					} else if (gvar) {
						wp += _ha_str(gwhat + wp, sizeof(gwhat) - wp, gvar->symbol);
						if (gaddr - gvar->addr) {
							wp += _ha_str(gwhat + wp, sizeof(gwhat) - wp, "+0x");
							wp += _ha_hex(gwhat + wp, sizeof(gwhat) - wp, gaddr - gvar->addr);
						}
					} else {
						wp += _ha_str(gwhat + wp, sizeof(gwhat) - wp, gp->name);
						wp += _ha_str(gwhat + wp, sizeof(gwhat) - wp, "+0x");
						wp += _ha_hex(gwhat + wp, sizeof(gwhat) - wp, gaddr - gp->orig_addr);
					}
					if (wp < (int)sizeof(gwhat)) gwhat[wp] = '\0'; else gwhat[sizeof(gwhat)-1] = '\0';

					// Format: " -- Global[NNN] M 0x ADDR\tVARIABLE\tFUNC()+OFF\tLIB\n"
					// For GOT: " -- Global[NNN] C 0x ADDR\t-> TARGET\tCALLER()+OFF\tLIB\n"
					char gbuf[512];
					int p = 0;
					#define R (int)(sizeof(gbuf) - p)
					p += _ha_str(gbuf+p, R, " -- Global[");
					p += _ha_dec(gbuf+p, R, wsh->globals_log_count);
					p += _ha_str(gbuf+p, R, "] ");
					p += _ha_str(gbuf+p, R, gmode);
					p += _ha_str(gbuf+p, R, " 0x");
					p += _ha_hex(gbuf+p, R, gaddr);
					p += _ha_str(gbuf+p, R, "\t");
					p += _ha_pad(gbuf+p, R, gwhat, 24);
					p += _ha_str(gbuf+p, R, "\t");
					if (sym) {
						p += _ha_str(gbuf+p, R, sym->symbol);
						p += _ha_str(gbuf+p, R, "()+");
						p += _ha_dec(gbuf+p, R, (unsigned long long)(get_fault_pc(u) - sym->addr));
						p += _ha_str(gbuf+p, R, "\t");
						p += _ha_str(gbuf+p, R, sym->libname);
					} else {
						p += _ha_str(gbuf+p, R, "pc:0x");
						p += _ha_hex(gbuf+p, R, (unsigned long long)get_fault_pc(u));
					}
					p += _ha_str(gbuf+p, R, "\n");
					#undef R
					if (p > 0) write(STDERR_FILENO, gbuf, p);
				}

				// Unprotect the faulting page so the instruction can re-execute
				unsigned long int page = (unsigned long int)s->si_addr & ~(globals_cached_pagesize - 1);
				mprotect((void*)page, globals_cached_pagesize, PROT_READ | PROT_WRITE | PROT_EXEC);

				// Set Trace Flag so we trap after one instruction
#if (defined(__i386__) || defined(__amd64__)) && defined(__linux__)
				u->uc_mcontext.gregs[REG_EFL] |= 0x100;
#else
				// TODO: on non-x86, implement single-step via
				// ptrace or hardware breakpoints.  For now the
				// page stays unprotected until the next
				// globals_protect_sections() cycle.
#endif

				in_globals_handler = 0;
				return; // Return to re-execute the faulting instruction
			}
		}
	}

	/**
	* Fault inside libcall()'s own post-processing (after the function under
	* test returned): this is a wsh bug, not behaviour of the function under
	* test. Report it loudly and do NOT record it as the call's first signal,
	* fault address or access reason -- that would silently corrupt learned
	* prototypes. Recover once; a second internal fault in the same libcall()
	* aborts rather than looping.
	*/
	if (wsh_in_post) {
		char ibuf[160];
		int ip = 0;

		wsh_in_post = 0;
		ip += _ha_str(ibuf + ip, (int)sizeof(ibuf) - ip, "\n[WSH INTERNAL FAULT] sig ");
		ip += _ha_dec(ibuf + ip, (int)sizeof(ibuf) - ip, (unsigned long long)signal);
		ip += _ha_str(ibuf + ip, (int)sizeof(ibuf) - ip, " addr 0x");
		ip += _ha_hex(ibuf + ip, (int)sizeof(ibuf) - ip, (unsigned long long)(uintptr_t)s->si_addr);
		ip += _ha_str(ibuf + ip, (int)sizeof(ibuf) - ip, " pc 0x");
		ip += _ha_hex(ibuf + ip, (int)sizeof(ibuf) - ip, (unsigned long long)get_fault_pc(u));
		ip += _ha_str(ibuf + ip, (int)sizeof(ibuf) - ip, " (in libcall post-processing, not attributed to the call)\n");
		write(STDERR_FILENO, ibuf, ip);

		if (wsh_internal_fault) {
			write(STDERR_FILENO, "[WSH INTERNAL FAULT] repeated: aborting\n", 40);
			_Exit(EXIT_FAILURE);
		}
		wsh_internal_fault = 1;
		errno = ENOTRECOVERABLE;
		wsh_recover(signal);
	}

	// The call under test is over: stop its timeout so a slow fault report
	// (backtrace on a slow CPU) cannot be cut short by SIGALRM, which would
	// leave wsh->in_fault set and misroute the next fault.
	sig_atomic_t was_in_call = wsh_in_call;	/* snapshot before clearing */
	wsh_in_call = 0;
	alarm(0);

	// No call to go back to and the heap is unusable: do not even try to
	// print the report below, it allocates memory.
	if ((signal == SIGABRT) && !wsh_jmp_ok) {
		wsh_recover(signal);
	}

	/**
	* Re-entrancy guard. If we fault again WHILE already handling a crash
	* (e.g. print_backtrace() unwinds through a corrupt/foreign stack and
	* dereferences a bad frame), do not recurse into the full handler -- that
	* second fault inside the handler is what turns a recoverable crash into a
	* core dump. Instead recover immediately via the known-good longjmp point.
	*/
	if (wsh->in_fault) {
		wsh->in_fault = 0;
		errno = ENOTRECOVERABLE;
		wsh_recover(signal);
	}
	wsh->in_fault = 1;

#if defined(__OpenBSD__) && (defined(__aarch64__) || defined(__mips__))
	/*
	 * OpenBSD/arm64 cannot decode the fault type in-process (execute-only
	 * .text, no ESR), so classify_fault() returns UNKNOWN there. Record the
	 * fault address, signal and PC up front -- BEFORE classify_fault() and
	 * before any allocating report -- so they are preserved regardless of
	 * the fault type being undecidable. Every other target is byte-for-byte
	 * unchanged (its classify succeeds and the existing block below records
	 * everything). READ/WRITE here is left to the page-protection method.
	 */
	if (!wsh->totsignals) {
		wsh->firstsignal = signal;
		wsh->firstsicode = s->si_code;
		wsh->faultaddr   = (void *)get_fault_addr(s, u);
		wsh->btcaller    = get_fault_pc(u);
		if (wsh->errcontext)
			memcpy(wsh->errcontext, u, sizeof(ucontext_t));
	}
#endif

	/**
	* When globals tracing is active, restore all tracked pages BEFORE
	* any libc calls (fprintf, snprintf, print_backtrace, getpagesize…).
	* Uses only mprotect syscalls — no libc dependency.  Does NOT free
	* the tracking structs: libcall still needs them for
	* globals_unprotect_sections() after the longjmp recovery.
	*/
	if (wsh->trace_globals && wsh->globals_prot) {
		globals_prot_t *_gp;
		unsigned long _pgsz = globals_cached_pagesize;
		if (_pgsz) {
			DL_FOREACH(wsh->globals_prot, _gp) {
				unsigned long _pg;
				for (_pg = _gp->addr; _pg < _gp->addr + _gp->size; _pg += _pgsz) {
					mprotect((void*)_pg, _pgsz, PROT_READ | PROT_WRITE | PROT_EXEC);
				}
			}
		}
	}

	/**
	* Get access type
	*/
	fault = classify_fault(signal, s, u);
	switch (fault) {
	case FAULT_WRITE:
		hfault = "Write";
		r = 2;
		accesscolor = YELLOW;
		break;
	case FAULT_EXEC:
		hfault = "Exec";
		r = 4;
		accesscolor = RED;
		break;
	case FAULT_READ:
		hfault = "Read";
		r = 1;
		accesscolor = GREEN;
		break;
	default:
		hfault = "Unknown";
		r = 8;
		accesscolor = BLUE;
		break;
	}

	/**
	* Get signal name
	*/
	signame = signaltoname(signal);

	/**
	* Get signal code
	*/
	sicode = sicode_strerror(signal, s);
	if (!sicode) {
		memset(defsicode, 0x00, 200);
		snprintf(defsicode, 199, "Error code %d", s->si_code);
		sicode = defsicode;
	}

	/**
	* Record the first signal BEFORE printing anything.
	*
	* The report below calls fprintf() and print_backtrace(), and
	* backtrace_symbols() mallocs. When the function under test has just
	* trashed the heap (e.g. memcpy() with a heap destination and a huge
	* length), that malloc() hits a glibc assertion and abort()s; the
	* re-entrant SIGABRT then longjmp()s out through the in_fault guard. With
	* the bookkeeping placed after the report, the fault (signal, address,
	* READ/WRITE reason) was lost and the trial learned nothing. Pure stores,
	* no allocation: safe here.
	*/
	if (!wsh->totsignals) {	// Save informations relative to first signal
		wsh->firstsignal = signal;
		wsh->firstsicode = s->si_code;
		wsh->faultaddr = (void *)get_fault_addr(s, u);
		wsh->reason = r;
		if (wsh->errcontext) {
			memcpy(wsh->errcontext, u, sizeof(ucontext_t));
		}
		wsh->btcaller = get_fault_pc(u);
	}

	if (!wsh->firsterrno) {
		wsh->firsterrno = errno;
	}			// Save first errno as firsterrno (treated separately)

	if (((wsh->totsignals == 0) && !was_in_call) || 1) {
		fprintf(stderr, "\n%s[%s]\t%s\t%p  pc=%p" BLUE "  (%s)\n" NORMAL, accesscolor, signame, hfault, (void *)get_fault_addr(s, u), (void *)get_fault_pc(u), sicode);

		{
			uintptr_t _pc = get_fault_pc(u);
			if (!was_in_call && (fault != FAULT_EXEC) && (fault != FAULT_UNKNOWN) && _pc && !msync((void *)(_pc & ~0xfffUL), getpagesize(), 0)) {
#ifndef __GNU__
				/* backtrace_symbols() mallocs; malloc() is not async-signal-safe.
				 * On GNU/Hurd/Mach it corrupts/stalls the handler after a fault or
				 * two (testfunc then stops early). It is diagnostic only, so skip
				 * it there; TAG/SIG recording is unaffected. */
				print_backtrace();
#endif
			}
		}

	}

	wsh->totsignals += 1;
	wsh->globalsignals += 1;

#ifdef DEBUG
	fprintf(stderr, "FATAL ERROR: Instruction Pointer 0x%012lx addr:%012lx\n", (unsigned long)get_fault_pc(u), (unsigned long)s->si_addr);
#endif

	/**
	* Restore execution from known good point
	*/
	wsh->in_fault = 0;		// handled cleanly; clear the re-entrancy guard
	errno = ENOTRECOVERABLE; /*EFAULT;*/
#ifdef __GNU__
	/* GNU/Hurd: SA_NODEFER is not honored as on Linux, and this longjmp
	 * bypasses sigreturn without restoring the signal mask, so the fault
	 * signal stays BLOCKED after recovery and the next fault is fatal
	 * (testfunc then stops after one trial per function). Unblock the fault
	 * signals here so each trial can fault and recover. sigprocmask() is
	 * async-signal-safe. No-op on Linux/BSD, where they are already clear. */
	{
		sigset_t _reef;
		sigemptyset(&_reef);
		sigaddset(&_reef, SIGSEGV);
		sigaddset(&_reef, SIGBUS);
		sigaddset(&_reef, SIGABRT);
		sigaddset(&_reef, SIGILL);
		sigprocmask(SIG_UNBLOCK, &_reef, NULL);
	}
#endif
	wsh_recover(signal);
}

/**
* Set all signal handlers
*/
int set_sighandlers(void)
{
	struct sigaction sa;

	sa.sa_flags = SA_SIGINFO | SA_RESTART | SA_NODEFER | SA_ONSTACK;
	sigemptyset(&sa.sa_mask);
	sa.sa_sigaction = sighandler;

	if (sigaction(SIGSEGV, &sa, NULL) == -1) {
		perror("sigaction");
		_Exit(EXIT_FAILURE);
	}

	if (sigaction(SIGABRT, &sa, NULL) == -1) {
		perror("sigaction");
		_Exit(EXIT_FAILURE);
	}

	if (sigaction(SIGILL, &sa, NULL) == -1) {
		perror("sigaction");
		_Exit(EXIT_FAILURE);
	}

	sa.sa_flags = SA_SIGINFO;
	sa.sa_sigaction = traphandler;
	if (sigaction(SIGTRAP, &sa, NULL) == -1) {
		perror("sigaction");
		_Exit(EXIT_FAILURE);
	}

	sa.sa_flags = SA_SIGINFO;
	sa.sa_sigaction = alarmhandler;
	if (sigaction(SIGALRM, &sa, NULL) == -1) {
		perror("sigaction");
		_Exit(EXIT_FAILURE);
	}

	sa.sa_flags = SA_SIGINFO;
	sa.sa_sigaction = inthandler;
	if (sigaction(SIGINT, &sa, NULL) == -1) {
		perror("sigaction");
		_Exit(EXIT_FAILURE);
	}

	sa.sa_sigaction = bushandler;
	sa.sa_flags = SA_SIGINFO ;
        sigfillset(&sa.sa_mask);
	if (sigaction(SIGBUS, &sa, NULL) == -1) {
		perror("sigaction");
		_Exit(EXIT_FAILURE);
	}

	return 0;
}

/**
* Set global variable is_stdinscript to 1 if there is data on stdin
*/
int test_stdin(void)
{
	struct pollfd fds;
	int ret = 0;

	fds.fd = 0;		/* fd corresponding to STDIN */
	fds.events = POLLIN;
	ret = poll(&fds, 1, 0);
	if (ret == 1) {
		wsh->is_stdinscript = 1;
		wsh->opt_hollywood = 0;
	} else if (ret == 0) {
		wsh->is_stdinscript = 0;
	} else {
		wsh->is_stdinscript = 0;
	}

	return 0;
}

int wsh_appear(lua_State * L)
{
	wsh->opt_appear = 1;
	rescan();
	parse_link_vdso();

	return 0;
}

int wsh_hide(lua_State * L)
{
	wsh->opt_appear = 0;
	rescan();

	return 0;
}

int verbose(lua_State * L)
{
	void *arg = 0;

	if (lua_isnumber(L, 1)) {
		arg = (unsigned long) lua_tonumber(L, 1);
	}

	printf(" -- Setting verbosity to %lu\n", (unsigned long)arg);
	wsh->opt_verbose = arg;

	return 0;
}

int hollywood(lua_State * L)
{
	void *arg = 0;

	if (lua_isnumber(L, 1)) {
		arg = (unsigned long) lua_tonumber(L, 1);
	}

	printf(" -- Setting hollywood to %lu\n", (unsigned long)arg);
	wsh->opt_hollywood = arg;

	if (wsh->opt_hollywood == 2) {
		printf(GREEN);
	}

	if (wsh->opt_hollywood == 1) {
		printf(NORMAL);
	}

	return 0;
}


/**
* Display mapped sections
*/
int map(lua_State * L)
{
	unsigned int count = 0;
	char *sizes[] = { "b", "Kb", "Mb", "Gb", "Tb", "Pb", "Hb" };
	double len = 0;
	int order = 0;
	struct section *s;

	s = zfirst;
	while (s != 0x00) {
		if (wsh->opt_hollywood) {
			char *pcolor = DARKGRAY;	// NORMAL

			switch (s->perms) {
			case 2:	// r--
				pcolor = GREEN;
				break;
			case 6:	// rw-
				pcolor = BLUE;
				break;
			case 3:	// r-x
				pcolor = RED;
				break;
			case 7:	// rwx
				pcolor = MAGENTA;
				break;
			default:
				break;
			}

			printf(GREEN "%012llx-%012llx" NORMAL "    %s    %s%s" NORMAL "\t\t%lu\n", s->init, s->end, s->hperms, pcolor, s->name, s->size / sysconf(_SC_PAGE_SIZE));
		} else {
			printf("%012llx-%012llx    %s    %s\t\t%lu\n", s->init, s->end, s->hperms, s->name, s->size / sysconf(_SC_PAGE_SIZE));
		}
		if (s->perms) {
			count += s->size / sysconf(_SC_PAGE_SIZE);
		}
		s = s->next;
	}

	len = count * sysconf(_SC_PAGE_SIZE);
	order = 0;
	while ((len >= 1024) && (order <= 3)) {
		order++;
		len = len / 1024;
	}

	printf(" --> total: %u pages mapped (%d %s)\n", count, (unsigned int) len, sizes[order]);

	return 0;
}

/**
* Pollute .bss sections
*/
int bsspolute(lua_State * L)
{
	sections_t *s = 0, *stmp = 0;
	char poison = 0xff;
	unsigned int num = 0;

	DL_FOREACH_SAFE(wsh->shdrs, s, stmp) {
		if((s->name)&&(!strncmp(s->name,".bss",4))){
			num++;
			if(num >= 4){
				printf("[%02u] 0x%012lx-0x%012lx    %s:%s\t%02x\t%s:%lu\t\t\n",num, s->addr, s->addr + s->size, s->name, s->perms, poison, s->libname, s->size);
				memset(s->addr, poison--, s->size);
			}
		}
		s = s->next;
	}

	return 0;
}


/**
* Helper: is this object part of wsh itself or its runtime dependencies?
* Used by GLOBALS_SCOPE_ALL to avoid trapping our own interpreter's data,
* which would deadlock the moment the signal handler or Lua touched a global.
*/
static int globals_is_self(char *libname)
{
	static const char *self[] = {
		"wsh",           // the interpreter binary itself
		"libwitch",      // the witch library
		"liblua", "lua5",// Lua runtime
		"libreadline", "libhistory", "libncurses", "libtinfo",
		// libc, libdl, libpthread, libm, librt are no longer excluded:
		// the signal handler uses write(2) instead of fprintf, so it
		// never touches libc globals and tracing libc is now safe.
		"libgcc", "ld-linux", "ld-musl", "libcapstone",
		"linux-vdso", "libstdc++",
		NULL
	};
	unsigned int i;
	const char *base;

	if (!libname) {
		return 1;	// unknown provenance: treat as self, stay safe
	}

	// Match on the BASENAME, not the full path: a libified target lives under
	// a /tmp/.wsh-NNNN/ directory, and matching "wsh" against the path would
	// wrongly exclude the target (e.g. /tmp/.wsh-155781/apache2.dbg) from the
	// "all" scope. The directory is not part of the object's identity.
	base = strrchr(libname, '/');
	base = base ? base + 1 : libname;

	for (i = 0; self[i]; i++) {
		if (strstr(base, self[i])) {
			return 1;
		}
	}
	return 0;
}

/**
* Helper: does this section fall within the active tracing scope?
*/
static int globals_section_in_scope(sections_t * s)
{
	switch (wsh->globals_scope) {
	case GLOBALS_SCOPE_NAMED:
		// Only the explicitly named object
		if (!wsh->globals_filter_lib || !s->libname) {
			return 0;
		}
		return strstr(s->libname, wsh->globals_filter_lib) ? 1 : 0;

	case GLOBALS_SCOPE_ALL:
		// Everything the loader mapped, minus wsh and its deps
		return globals_is_self(s->libname) ? 0 : 1;

	case GLOBALS_SCOPE_TARGET:
	default:
		// Only the binary last loaded via loadbin()
		if (!wsh->globals_target_lib || !s->libname) {
			return 0;
		}
		return strstr(s->libname, wsh->globals_target_lib) ? 1 : 0;
	}
}

/**
* Helper: protect data sections for globals tracing
* Iterates over known shdrs and mprotects .data, .bss, .rodata to PROT_NONE.
* Builds the globals_prot linked list for the signal handlers to check.
*/
static void globals_protect_sections(void)
{
	sections_t *s = 0, *stmp = 0;
	unsigned long int pagesize = sysconf(_SC_PAGE_SIZE);

	// Cache page size for the signal handlers (they cannot call sysconf
	// when libc .data is PROT_NONE).
	if (!globals_cached_pagesize) globals_cached_pagesize = pagesize;

	// Free any previous protection list
	globals_prot_t *gp = NULL, *gtmp = NULL;
	DL_FOREACH_SAFE(wsh->globals_prot, gp, gtmp) {
		DL_DELETE(wsh->globals_prot, gp);
		free(gp);
	}
	wsh->globals_prot = NULL;

	// Phase 1: build the tracking list with all allocations BEFORE any
	// mprotect.  When tracing libc, protecting a .data page that holds
	// malloc's arena metadata would make subsequent calloc() calls fault.
	DL_FOREACH_SAFE(wsh->shdrs, s, stmp) {
		if (!s->name || !s->addr || !s->size) {
			continue;
		}

		// Honor the active scope (target binary / all objects / named lib)
		if (!globals_section_in_scope(s)) {
			continue;
		}

		// Only trace data sections: .data, .bss, .rodata
		// When GOT tracing is enabled, also include .got and .got.plt
		int is_data = (!strncmp(s->name, ".data", 5) ||
		               !strncmp(s->name, ".bss", 4) ||
		               !strncmp(s->name, ".rodata", 7));
		int is_got  = (wsh->trace_got &&
		               (!strncmp(s->name, ".got.plt", 8) ||
		                !strcmp(s->name, ".got")));
		if (!is_data && !is_got) {
			continue;
		}

		// Page-align the region
		unsigned long int aligned_addr = s->addr & ~(pagesize - 1);
		unsigned long int aligned_end = (s->addr + s->size + pagesize - 1) & ~(pagesize - 1);
		unsigned long int aligned_size = aligned_end - aligned_addr;

		// Make sure we're not protecting our own pages
		// (check that the section doesn't overlap with wsh globals or the stack)
		if ((unsigned long int)wsh >= aligned_addr && (unsigned long int)wsh < aligned_end) {
			continue;
		}

		// Record the protection
		globals_prot_t *prot = calloc(1, sizeof(globals_prot_t));
		if (!prot) continue;
		prot->addr = aligned_addr;
		prot->size = aligned_size;
		prot->orig_addr = s->addr;
		prot->orig_size = s->size;
		prot->name = s->name;
		prot->libname = s->libname;
		// Capture the real original protection so .rodata (r--) is not
		// restored writable. Fall back to RW for writable data sections.
		prot->orig_prot = 0;
		if (s->perms) {
			if (s->perms[0] == 'r') prot->orig_prot |= PROT_READ;
			if (s->perms[1] == 'w') prot->orig_prot |= PROT_WRITE;
			if (s->perms[2] == 'x') prot->orig_prot |= PROT_EXEC;
		}
		if (prot->orig_prot == 0) {
			prot->orig_prot = PROT_READ | PROT_WRITE;
		}

		DL_APPEND(wsh->globals_prot, prot);
	}

	// Phase 2a: print verbose output while libc is still writable.
	if (wsh->opt_verbose) {
		globals_prot_t *gp2 = NULL;
		DL_FOREACH(wsh->globals_prot, gp2) {
			printf(" -- Protecting %s\t0x%012lx-0x%012lx (%lu bytes, %lu pages)\t%s\n",
				gp2->name, gp2->addr, gp2->addr + gp2->size, gp2->size,
				gp2->size / pagesize, gp2->libname);
		}
	}

	// Phase 2b: apply mprotect on every recorded section.  All heap
	// allocations and I/O are done, so it is safe to remove permissions
	// from libc's malloc arena and stdio pages.
	{
		globals_prot_t *gp2 = NULL;
		DL_FOREACH(wsh->globals_prot, gp2) {
			mprotect((void*)gp2->addr, gp2->size, PROT_NONE);
		}
	}
}

/**
* Helper: restore all protected sections to their original permissions
*/
static void globals_unprotect_sections(void)
{
	globals_prot_t *gp = NULL, *gtmp = NULL;

	// Phase 1: restore all page permissions BEFORE any free().
	// free() needs the malloc arena in libc .data to be writable;
	// if we interleave mprotect+free, a free() may hit a still-
	// protected arena page.
	DL_FOREACH(wsh->globals_prot, gp) {
		mprotect((void*)gp->addr, gp->size, gp->orig_prot);
	}

	// Phase 2: free the tracking structs now that all pages are writable.
	DL_FOREACH_SAFE(wsh->globals_prot, gp, gtmp) {
		DL_DELETE(wsh->globals_prot, gp);
		free(gp);
	}
	wsh->globals_prot = NULL;
}

/**
* Helper: poison data sections with marker bytes
*/
static void globals_poison_sections(void)
{
	sections_t *s = 0, *stmp = 0;
	unsigned char poison = 0xDE;
	unsigned int num = 0;

	DL_FOREACH_SAFE(wsh->shdrs, s, stmp) {
		if (!s->name || !s->addr || !s->size) continue;

		// Honor the active scope (target binary / all objects / named lib)
		if (!globals_section_in_scope(s)) continue;

		// Only poison writable data: .bss and .data (never .rodata)
		if (!strncmp(s->name, ".bss", 4) || !strncmp(s->name, ".data", 5)) {
			num++;
			printf(" -- Poisoning %s 0x%012lx (%lu bytes) with 0x%02x\t%s\n",
				s->name, s->addr, s->size, poison, s->libname);
			memset((void*)s->addr, poison, s->size);
			poison--;
		}
	}

	if (num == 0) {
		printf(" -- Nothing poisoned (no writable data sections in scope)\n");
	}
}

/**
* Enable globals tracing.
*
* Usage from lua:
*   globalstrace()            -- default: only the binary last loaded via loadbin()
*   globalstrace("all")       -- every loaded object except wsh and its runtime deps
*   globalstrace("*")         -- synonym for "all"
*   globalstrace("libfoo.so") -- only the object whose name contains this string
*/
static int globalstrace(lua_State * L)
{
	if (wsh->globals_filter_lib) {
		free(wsh->globals_filter_lib);
		wsh->globals_filter_lib = NULL;
	}

	if (lua_isstring(L, 1)) {
		const char *arg = luaL_checkstring(L, 1);

		if (!strcmp(arg, "all") || !strcmp(arg, "*")) {
			wsh->globals_scope = GLOBALS_SCOPE_ALL;
			printf(" -- Globals tracing enabled (scope: all objects, including libc)\n");
		} else {
			wsh->globals_scope = GLOBALS_SCOPE_NAMED;
			wsh->globals_filter_lib = strdup(arg);
			printf(" -- Globals tracing enabled (scope: object matching \"%s\")\n", arg);
		}
	} else {
		wsh->globals_scope = GLOBALS_SCOPE_TARGET;
		if (wsh->globals_target_lib) {
			printf(" -- Globals tracing enabled (scope: target binary \"%s\")\n",
				wsh->globals_target_lib);
		} else {
			printf(" -- Globals tracing enabled (scope: target binary -- none loaded yet,"
				" use loadbin() or globalstrace(\"all\"))\n");
		}
	}

	wsh->trace_globals = 1;

	// Allocate the log buffer if not already done
	if (!wsh->globals_log) {
		wsh->globals_log = calloc(GLOBALS_LOG_MAX, sizeof(global_access_t));
	}

	return 0;
}

/**
* Disable globals tracing
*/
static int unglobalstrace(lua_State * L)
{
	wsh->trace_globals = 0;
	printf(" -- Globals tracing disabled\n");
	return 0;
}

/**
* Enable GOT/PLT tracing: detect inter-function calls via mprotect on .got/.got.plt.
*
* Must be combined with globals_trace() — the GOT sections are protected/unprotected
* by the same globals_protect_sections()/globals_unprotect_sections() machinery.
*
* Usage:
*   globals_trace("all")   -- enable globals tracing first
*   got_trace()            -- then enable GOT call detection
*
* In verbose mode, GOT accesses appear as mode "C" (Call):
*   -- Global[NNN] C 0xADDR  -> target_func  caller()+OFF  libname
*/
static int gottrace(lua_State * L)
{
	wsh->trace_got = 1;
	printf(" -- GOT/PLT call tracing enabled\n");
	printf(" -- NOTE: requires globals_trace() to be active for mprotect to be applied\n");
	return 0;
}

/**
* Disable GOT/PLT call tracing
*/
static int ungottrace(lua_State * L)
{
	wsh->trace_got = 0;
	printf(" -- GOT/PLT call tracing disabled\n");
	return 0;
}

/**
* Enable poisoning of data sections before libcall.
*
* Accepts the same optional scope argument as globalstrace() ("all", "*", or a
* library-name substring). Called with no argument it poisons whatever scope is
* already active (default: the target binary), so globalstrace("all") +
* globalspoison() behave as expected.
*/
static int globalspoison(lua_State * L)
{
	if (lua_isstring(L, 1)) {
		const char *arg = luaL_checkstring(L, 1);

		if (!strcmp(arg, "all") || !strcmp(arg, "*")) {
			wsh->globals_scope = GLOBALS_SCOPE_ALL;
		} else {
			wsh->globals_scope = GLOBALS_SCOPE_NAMED;
			if (wsh->globals_filter_lib) free(wsh->globals_filter_lib);
			wsh->globals_filter_lib = strdup(arg);
		}
	}

	wsh->globals_poison = 1;
	printf(" -- Globals poisoning enabled\n");
	return 0;
}

/**
* Disable poisoning of data sections
*/
static int unglobalspoison(lua_State * L)
{
	wsh->globals_poison = 0;
	printf(" -- Globals poisoning disabled\n");
	return 0;
}

/**
* Display the globals access log from the last libcall
* Returns a Lua table of all accesses
*/
static int globals_show(lua_State * L)
{
	unsigned int i;

	if (!wsh->globals_log || wsh->globals_log_count == 0) {
		printf(" -- No global accesses recorded\n");
		lua_newtable(L);
		return 1;
	}

	printf("\n -- Global variable accesses: %u\n\n", wsh->globals_log_count);
	printf("  %-5s %-4s %-14s %-28s %-20s %s\n", "Num", "Mode", "Address", "Variable", "Section+Offset", "Accessed by");
	printf("  %-5s %-4s %-14s %-28s %-20s %s\n", "---", "----", "-------", "--------", "--------------", "-----------");

	lua_newtable(L);

	for (i = 0; i < wsh->globals_log_count; i++) {
		global_access_t *e = &wsh->globals_log[i];
		char *mode = e->is_atomic ? "A" : (e->fault == FAULT_WRITE) ? "W" : (e->fault == FAULT_READ) ? "R" : "X";

		symbols_t *sym = symbol_from_addr(e->rip);
		char syminfo[256];
		if (sym) {
			snprintf(syminfo, sizeof(syminfo), "%s()+%lu", sym->symbol, e->rip - sym->addr);
		} else {
			snprintf(syminfo, sizeof(syminfo), "0x%lx", e->rip);
		}

		// Re-resolve the variable and section FROM THE ADDRESS at display
		// time, rather than trusting pointers stored during the trace: a
		// rescan()/load_symtab() between trace and show frees and rebuilds
		// the sections/symbols tables (so stored pointers would dangle), and
		// re-resolving also means names that became known after the trace
		// (e.g. a .symtab just loaded) show up without re-running the call.
		symbols_t *gv = object_from_addr(e->addr);
		sections_t *sec = section_from_addr(e->addr);
		const char *secname = sec ? sec->name : (e->section_name ? e->section_name : "?");
		unsigned long int secoff = sec ? (e->addr - sec->addr) : e->offset;

		// Variable name when resolved, else "<section+offset>" to make clear
		// the name was unavailable (stripped / non-exported).
		char varinfo[256];
		if (gv) {
			unsigned long int voff = e->addr - gv->addr;
			if (voff) {
				snprintf(varinfo, sizeof(varinfo), "%s+0x%lx", gv->symbol, voff);
			} else {
				snprintf(varinfo, sizeof(varinfo), "%s", gv->symbol);
			}
		} else {
			snprintf(varinfo, sizeof(varinfo), "<%s+0x%lx>", secname, secoff);
		}

		printf("  [%03u] %-4s 0x%012lx %-28s %s+0x%-12lx %s\n",
			i + 1, mode, e->addr, varinfo, secname, secoff, syminfo);

		// Also build a Lua table entry
		lua_pushinteger(L, i + 1);
		lua_newtable(L);

		lua_pushstring(L, "addr");
		lua_pushinteger(L, e->addr);
		lua_settable(L, -3);

		lua_pushstring(L, "rip");
		lua_pushinteger(L, e->rip);
		lua_settable(L, -3);

		lua_pushstring(L, "mode");
		lua_pushstring(L, mode);
		lua_settable(L, -3);

		lua_pushstring(L, "atomic");
		lua_pushboolean(L, e->is_atomic);
		lua_settable(L, -3);

		lua_pushstring(L, "section");
		lua_pushstring(L, secname);
		lua_settable(L, -3);

		lua_pushstring(L, "offset");
		lua_pushinteger(L, secoff);
		lua_settable(L, -3);

		// Resolved global variable name (nil when stripped / unknown)
		if (gv) {
			lua_pushstring(L, "var");
			lua_pushstring(L, gv->symbol);
			lua_settable(L, -3);

			lua_pushstring(L, "var_offset");
			lua_pushinteger(L, e->addr - gv->addr);
			lua_settable(L, -3);
		}

		if (sym) {
			lua_pushstring(L, "symbol");
			lua_pushstring(L, sym->symbol);
			lua_settable(L, -3);

			lua_pushstring(L, "libname");
			lua_pushstring(L, sym->libname);
			lua_settable(L, -3);
		}

		lua_settable(L, -3);
	}

	printf("\n  Execution hash: g:%016llx\n\n", wsh->globals_hash);

	return 1;
}


/**
* Find a global data object (STT_OBJECT) by exact name, optionally restricted
* to a library whose name contains 'libfilter'. Returns the tightest match.
*/
static symbols_t *object_by_name(const char *name, const char *libfilter)
{
	symbols_t *s = 0, *stmp = 0, *res = 0;

	DL_FOREACH_SAFE(wsh->symbols, s, stmp) {
		if (!s->htype || strncmp(s->htype, "Object", 6)) { continue; }
		if (!s->symbol || strcmp(s->symbol, name)) { continue; }
		if (libfilter && (!s->libname || !strstr(s->libname, libfilter))) { continue; }
		if (!res || (s->size && s->size < res->size)) { res = s; }
	}
	return res;
}

/**
* Return the runtime address (and size) of a global data object by name.
*
* Usage from lua:
*   addr      = globals_addr("name")
*   addr      = globals_addr("name", "libfoo")
*   addr,size = globals_addr("name")
*
* Handy when a resolved name is not a valid Lua identifier -- e.g. an
* LTO-privatized static like "server_banner.lto_priv.0", which cannot be
* written as a bare global -- so it can be inspected by name:
*   hexdump(globals_addr("server_banner.lto_priv.0"))        -- dumps its size
*   hexdump(globals_addr("server_banner.lto_priv.0"), 32)    -- dumps 32 bytes
* Returns nil when no such data object is known.
*/
static int globals_addr(lua_State * L)
{
	const char *name = luaL_checkstring(L, 1);
	const char *lib = lua_isstring(L, 2) ? lua_tostring(L, 2) : 0;
	symbols_t *s = object_by_name(name, lib);

	if (!s) { lua_pushnil(L); return 1; }
	lua_pushinteger(L, s->addr);
	lua_pushinteger(L, s->size);
	return 2;	// address, size (size ignored when caller uses only the first)
}

/**
* __index metamethod for a reified globals table: read a global's live value
* by name. Scalars (size 1/2/4/8) come back as integers; anything else as a
* Lua string of the raw bytes. Unmapped memory yields nil rather than a fault.
*/
static int globals_reify_index(lua_State * L)
{
	const char *name = lua_tostring(L, 2);
	const char *libfilter = 0;
	symbols_t *s = 0;
	unsigned long int addr = 0;

	// Optional library filter was stored as upvalue 1 (may be nil)
	if (lua_isstring(L, lua_upvalueindex(1))) {
		libfilter = lua_tostring(L, lua_upvalueindex(1));
	}

	if (!name) { lua_pushnil(L); return 1; }
	s = object_by_name(name, libfilter);
	if (!s || !s->size) { lua_pushnil(L); return 1; }
	addr = s->addr;

	// Don't fault on unmapped / partially mapped objects
	if (msync((void*)(addr & ~0xfffUL), s->size, 0) != 0) { lua_pushnil(L); return 1; }

	switch (s->size) {
	case 1: lua_pushinteger(L, *(unsigned char *)addr);       break;
	case 2: lua_pushinteger(L, *(unsigned short *)addr);      break;
	case 4: lua_pushinteger(L, *(unsigned int *)addr);        break;
	case 8: lua_pushinteger(L, *(unsigned long int *)addr);   break;
	default: lua_pushlstring(L, (char *)addr, s->size);       break;
	}
	return 1;
}

/**
* __newindex metamethod: write a global's live value by name. A number is
* stored at the object's width (1/2/4/8, wider truncates to 8); a string is
* memcpy'd up to the object's size.
*/
static int globals_reify_newindex(lua_State * L)
{
	const char *name = lua_tostring(L, 2);
	const char *libfilter = 0;
	symbols_t *s = 0;
	unsigned long int addr = 0;

	if (lua_isstring(L, lua_upvalueindex(1))) {
		libfilter = lua_tostring(L, lua_upvalueindex(1));
	}

	if (!name) { return 0; }
	s = object_by_name(name, libfilter);
	if (!s || !s->size) { return luaL_error(L, "globals: no writable global named '%s'", name); }
	addr = s->addr;

	if (msync((void*)(addr & ~0xfffUL), s->size, 0) != 0) {
		return luaL_error(L, "globals: '%s' is not mapped", name);
	}

	if (lua_isnumber(L, 3)) {
		unsigned long int v = (unsigned long int) lua_tointeger(L, 3);
		switch (s->size) {
		case 1: *(unsigned char *)addr      = (unsigned char) v;  break;
		case 2: *(unsigned short *)addr     = (unsigned short) v; break;
		case 4: *(unsigned int *)addr       = (unsigned int) v;   break;
		default: *(unsigned long int *)addr = v;                  break;
		}
	} else if (lua_isstring(L, 3)) {
		size_t len = 0;
		const char *p = lua_tolstring(L, 3, &len);
		memcpy((void*)addr, p, len < s->size ? len : s->size);
	} else {
		return luaL_error(L, "globals: unsupported value type for '%s'", name);
	}
	return 0;
}

/**
* Reify global variables: return a proxy table through which every data
* object (STT_OBJECT) can be read and written live by its symbol name.
*
* Usage from lua:
*   g = globals_reify()            -- all known data objects
*   g = globals_reify("libfoo")    -- restrict to objects from this library
*   print(g.some_global)           -- read live value
*   g.some_global = 0x41           -- write it back
*
* Names resolve through the symbol table, so this covers every global whose
* symbol is known (exported globals survive strip; see globals tracing notes
* for the .dynsym-vs-.symtab limitation). Scalars reify as integers, larger
* objects as raw byte strings; for a C struct view use ptr2struct() with the
* object's address.
*/
static int globals_reify(lua_State * L)
{
	const char *libfilter = 0;
	unsigned int count = 0;
	symbols_t *s = 0, *stmp = 0;

	if (lua_isstring(L, 1)) { libfilter = luaL_checkstring(L, 1); }

	// Count what we can reach, for a short informational line
	DL_FOREACH_SAFE(wsh->symbols, s, stmp) {
		if (!s->htype || strncmp(s->htype, "Object", 6)) { continue; }
		if (libfilter && (!s->libname || !strstr(s->libname, libfilter))) { continue; }
		count++;
	}
	printf(" -- Reified %u global object(s)%s%s: index by name (read/write)\n",
		count, libfilter ? " from " : "", libfilter ? libfilter : "");

	// Build the proxy table and attach a metatable whose __index/__newindex
	// carry the (optional) library filter as an upvalue.
	lua_newtable(L);				// proxy
	lua_newtable(L);				// metatable

	lua_pushstring(L, "__index");
	if (libfilter) { lua_pushstring(L, libfilter); } else { lua_pushnil(L); }
	lua_pushcclosure(L, globals_reify_index, 1);
	lua_settable(L, -3);

	lua_pushstring(L, "__newindex");
	if (libfilter) { lua_pushstring(L, libfilter); } else { lua_pushnil(L); }
	lua_pushcclosure(L, globals_reify_newindex, 1);
	lua_settable(L, -3);

	lua_setmetatable(L, -2);			// proxy now has the metatable
	return 1;					// return the proxy table
}


/**
* Search a pattern in memory
*/
static char *searchmem(char *start, char *pattern, unsigned int patternlen, unsigned int memsz)
{
	unsigned int i = 0;
	char *ptr = 0;
	unsigned int uplim = 0;

	ptr = start;
	uplim = memsz - patternlen;

	for (i = 0; (i < uplim) && (uplim > 0); i++) {
		if (!memcmp(ptr + i, pattern, patternlen)) {
			return ptr + i;
		}
	}

	return 0;
}

/**
* ralloc(unsigned int size, unsigned char poison);
* allocate 1 page set to 0x00, set size bytes to poison, remap the page R only
*/
int ralloc(lua_State * L)
{
	unsigned int size = 0;
	unsigned char poison = 0;
	unsigned long int ret = 0;
	char *ptr = 0;
	unsigned int sz = 0;
	unsigned long int baseaddr = 0;

	read_arg1(size);
	read_arg2(poison);

	sz = getpagesize();

	baseaddr = (default_poison + global_xalloc)*XALLOC_ADDR_MULTIPLIER;
	ptr = mmap(baseaddr, sz, PROT_WRITE|PROT_READ, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);

	if(ptr == MAP_FAILED){
		fprintf(stderr, "ERROR: malloc() : %s",strerror(errno));
		return 0;
	}

	ret = ptr;		// compute return address

	if(wsh->opt_verbosetrace){
		printf("-- ralloc() ptr:%p, size:%u, ret:%lx\t[%lx-%lx]\n", ptr, sz, ret, ret, ret + size);
	}

	mprotect(ptr, sz, PROT_EXEC | PROT_READ | PROT_WRITE);

	mymemset(ptr, poison ? poison : default_poison + global_xalloc, sz);	// map with default poison bytes
	global_xalloc++;

	mymemset(ptr,poison, size % 4096);

	mprotect(ptr, sz, PROT_READ);

	lua_pushlightuserdata(L, ret);

	return 1;
}

/**
* xalloc(unsigned int size,  unsigned char poison, unsigned int perms);
* Allocate size bytes (% getpagesize())
*
* The mapping auto-references itself, unless a poison byte is given
*
* [page unmaped]
* [mapped][OURPTR, size]
* [page unmaped]
*/

ATTRIBUTE_NO_SANITIZE_ADDRESS
int xalloc(lua_State * L)
{
	unsigned int size = 0;
	unsigned int perms = 0;
	unsigned char poison = 0;
	unsigned long int ret = 0;
	char *ptr = 0;
	unsigned long int *ptr2 = 0;
	unsigned int sz = 0;
	unsigned long int baseaddr = 0;

	read_arg1(size);
	read_arg2(poison);
	read_arg3(perms);

	size = size % 4096;

	sz = getpagesize()*3;

	baseaddr = (default_poison + global_xalloc)*XALLOC_ADDR_MULTIPLIER - getpagesize();
	ptr = mmap(baseaddr, sz, PROT_WRITE|PROT_READ, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0);

	if(ptr == MAP_FAILED){
		fprintf(stderr, "ERROR: malloc() : %s",strerror(errno));
		return 0;
	}

	ret = ptr + 2*getpagesize() - size;		// compute return address

	if(wsh->opt_verbosetrace){
		printf("-- ptr:%p, size:%u, ret:%lx\t[%lx-%lx]\n", ptr, sz, ret, ret, ret + size);
	}

	mprotect(ptr, sz, PROT_EXEC | PROT_READ | PROT_WRITE);

	mymemset(ptr, poison ? poison : default_poison + global_xalloc, sz);	// map with default poison bytes
	global_xalloc++;

	if(!poison){	// If autoref, overwrite all the content with address of our own buffer

		/*
		 * Fill with 8-byte copies of the buffer base (ret). Use memcpy, not
		 * *ptr2 = ret: when `size` is not a multiple of 8, ret (= pagebase -
		 * size) is not 8-aligned, so a direct doubleword store traps
		 * SIGBUS/BUS_ADRALN on strict-alignment targets (sparc64). That fault
		 * is raised at startup, outside a fuzz trial, so the handler cannot
		 * siglongjmp out of it -> it re-executes and loops forever, hanging the
		 * annotate startup script (testfunc never gets defined). memcpy is
		 * byte-wise (alignment-safe) and writes identical bytes on every arch,
		 * so autoref content -- and SAL results elsewhere -- are unchanged.
		 */
		for(ptr2 = ptr; ptr2 < (unsigned long*)(ptr + sz) ; ptr2++){	// all 3 pages
			memcpy(ptr2, &ret, sizeof(ret));
		}

		for(ptr2 = ret; ptr2 < (unsigned long*)(ret + size) ; ptr2++){	// just our small allocated part
			memcpy(ptr2, &ret, sizeof(ret));
		}
	}

	mprotect(ptr, sz, perms ? perms : PROT_READ | PROT_WRITE | PROT_EXEC);

	mprotect(ptr+2*getpagesize(), getpagesize(), PROT_NONE);	// Third page is remapped with no permissions

	lua_pushlightuserdata(L, ret);

	return 1;
}

/**
* Release a bloc allocated via xalloc()
*/
void xfree(lua_State * L)
{
	void *ptr = 0, *trueptr = 0;
	unsigned int sz = 0;

	sz = 3*getpagesize();
	read_arg1(ptr);

	trueptr = ((unsigned long int)ptr & ~0xfff)-0x1000;
	mprotect(trueptr, sz, PROT_EXEC | PROT_READ | PROT_WRITE);
	memset(trueptr, 0x00, sz);
	munmap(trueptr, sz);
}

void traceunaligned(lua_State * L)
{
	wsh->trace_singlebranch = 0;
	wsh->trace_singlestep = 0;
	wsh->trace_unaligned = 1;
}

void untraceunaligned(lua_State * L)
{
	wsh->trace_singlebranch = 0;
	wsh->trace_singlestep = 0;
	wsh->trace_unaligned = 0;
}

void singlestep(lua_State * L)
{
	wsh->trace_singlebranch = 0;
	wsh->trace_singlestep = 1;
	wsh->trace_unaligned = 0;
}

void unsinglestep(lua_State * L)
{
	wsh->trace_singlebranch = 0;
	wsh->trace_singlestep = 0;
	wsh->trace_unaligned = 0;
}


void systrace(lua_State * L)
{
	wsh->trace_strace = 1;
	wsh->trace_rtrace = 0;
}

void rtrace(lua_State * L)
{
	wsh->trace_rtrace = 1;
	wsh->trace_strace = 0;
}

void unsystrace(lua_State * L)
{
	wsh->trace_rtrace = 0;
	wsh->trace_strace = 0;
}

void unrtrace(lua_State * L)
{
	wsh->trace_rtrace = 0;
	wsh->trace_strace = 0;
}


void verbosetrace(lua_State * L)
{
	wsh->opt_verbosetrace = 1;
}

void unverbosetrace(lua_State * L)
{
	wsh->opt_verbosetrace = 0;
}

void singlebranch(lua_State * L)
{

	//
	// Technically, it may be possible to give wsh apabilities to run BTR without uid 0
	//
	// sudo setcap cap_sys_rawio=ep ./wsh

	if(getuid() != 0){
		fprintf(stderr, "ERROR: You need root privileges to use Branch Tracing\n");
		return;
	}

	// Load LKMs in kernel land
	system("sudo modprobe cpuid");
	system("sudo modprobe msr");


	wsh->trace_singlebranch = 1;
	wsh->trace_singlestep = 0;
	wsh->trace_unaligned = 0;
}

void unsinglebranch(lua_State * L)
{
	wsh->trace_singlebranch = 0;
	wsh->trace_singlestep = 0;
	wsh->trace_unaligned = 0;
}

/**
* Search a given value in memory
*
* grepptr(Pattern, patternlen, hexadumplen, nbytesbeforematch)
*
*/
int grepptr(lua_State * L)
{
	char *match = 0;
	int count = 1;
	unsigned int dumplen = 200;
	unsigned int k = 0;

	unsigned long int p = 0;
	char pattern[9];
	unsigned int patternsz = 0;
	unsigned int aligned = 0;

	sections_t *s = 0, *stmp = 0;

	read_arg1(p);
	read_arg2(patternsz);
	read_arg3(aligned);

	if (!patternsz) {
		patternsz = sizeof(unsigned long int);
	}
	if (patternsz > 8) {
		fprintf(stderr, "ERROR: Wrong pattern size:%u > 8\n", patternsz);
	}

	printf(" -- Searching Pointer: 0x%lx (length:%u aligned:%u)\n", p, patternsz, aligned);
	memset(pattern, 0x00, 9);
	memcpy(pattern, &p, patternsz);

	/* create result table */
	lua_newtable(L);

	DL_FOREACH_SAFE(wsh->shdrs, s, stmp) {
		k = 0;
		if (!msync(s->addr&~0xfff, s->size, 0)) {
		      searchagain:
			match = searchmem(s->addr + k, pattern, patternsz, s->size - k);
			if (match) {
				if (wsh->opt_hollywood) {
					printf("    match[" GREEN "%d" NORMAL "] at " GREEN "%p" NORMAL " %lu bytes within:%lx-%lx:" GREEN "%s:%s" NORMAL ":%s\n\n", count, match,
					       match - (char *) s->addr, s->addr, s->addr + s->size, s->libname, s->name, s->perms);
				} else {
					printf("    match[%d] at %p %lu bytes within:%lx-%lx:%s:%s\n\n", count, match, match - (char *) s->addr, s->addr, s->addr + s->size, s->name, s->perms);
				}
				int delta = (char *) (s->addr+s->size) - match;
				if (delta > (int)dumplen) {
					delta = dumplen;
				};
				hexdump((unsigned char*)match, patternsz + delta, 0, patternsz);	// Colorize match
				printf("\n");

				/* Add symbol to Lua table */
				lua_pushnumber(L, count);		/* push key */
				lua_pushinteger(L, (unsigned long int)match);		/* push value : matching address */
			        lua_settable(L, -3);

				count++;
				k = match - s->addr + 1;
				goto searchagain;
			}
		}
//		s = s->next;
	}

	return 1;
}

/**
* Load a binary into the address space
*/
int loadbin(lua_State * L)
{
	char *libname = 0;

	read_arg1(libname);
	if(!libname){
		printf("ERROR: missing name of binary to load\n");
		return 0;
	}

	do_loadlib(libname);
	rescan();
	
	return 0;
}


/**
* search a pattern over all sections mapped in memory
*/
int grep(lua_State * L)
{				// Pattern, patternlen, hexadumplen, nbytesbeforematch
	char *match = 0;
	int count = 0;
	char *pattern = 0;
	unsigned int patternlen = 0;
	unsigned int dumplen = 0;
	unsigned int nbytesbeforematch = 0;
	unsigned int k = 0;

	sections_t *s, *stmp;

	read_arg1(pattern);
	read_arg2(patternlen);
	read_arg3(dumplen);
	read_arg(nbytesbeforematch, 4);

	// Enforce sane defaults on optional arguments
	if (!patternlen) {
		patternlen = strlen(pattern);
	}
	if (!dumplen) {
		dumplen = 200;
	}

	/* create result table */
	lua_newtable(L);

	DL_FOREACH_SAFE(wsh->shdrs, s, stmp) {
		k = 0;
		if (!msync(s->addr&~0xfff, s->size, 0)) {
		      searchagain:
			match = searchmem(s->addr + k, pattern, patternlen, s->size - k);
			if (match) {
				if (wsh->opt_hollywood) {
					printf("    match[" GREEN "%d" NORMAL "] at " GREEN "%p" NORMAL " %lu bytes within:%lx-%lx:" GREEN "%s:%s" NORMAL ":%s\n\n", count + 1, match,
					       match - (char *) s->addr, s->addr, s->addr + s->size, s->libname, s->name, s->perms);
				} else {
					printf("    match[%d] at %p %lu bytes within:%lx-%lx:%s:%s\n\n", count + 1, match, match - (char *) s->addr, s->addr, s->addr + s->size, s->name, s->perms);
				}
				int delta = (char *) (s->addr+s->size) - match;
				if (delta > (int)dumplen) {
					delta = dumplen;
				};
				hexdump((unsigned char*)(match - nbytesbeforematch), patternlen + delta, nbytesbeforematch, patternlen);	// Colorize match
				printf("\n");

				/* Add symbol to Lua table */
				lua_pushnumber(L, count + 1);		/* push key */
				lua_pushinteger(L, (unsigned long int)match);		/* push value : matching address */
			        lua_settable(L, -3);

				count++;
				k = match - s->addr + 1;
				goto searchagain;
			}
		}
	}

	return 1;
}

/*
* Return a section from an address
*/
static struct section *sec_from_addr(unsigned long int addr)
{
	struct section *s = zfirst;

	while (s != 0x00) {
		if ((s->init <= addr) && (s->end > addr)) {
			return s;
		}
	}

	return 0;
}

/**
* Our own version of memcpy callable from LUA
*/
int priv_memcpy(lua_State * L)
{
	void *arg1 = 0, *arg2 = 0, *arg3 = 0;
	int ret = 0;

	read_arg1(arg1);
	read_arg2(arg2);
	read_arg3(arg3);

	ret = memcpy(arg1, arg2, arg3);

	// Push number of results as lua return variable
	lua_pushinteger(L, ret);

	return 1;
}

/**
* Our own version of strcpy callable from LUA
*/
int priv_strcpy(lua_State * L)
{
	void *arg1 = 0, *arg2 = 0;
	int ret = 0;

	read_arg1(arg1);
	read_arg2(arg2);

	ret = strcpy(arg1, arg2);

	// Push number of results as lua return variable
	lua_pushinteger(L, ret);

	return 1;
}

/**
* Our own version of strcat callable from LUA
*/
int priv_strcat(lua_State * L)
{
	void *arg1 = 0, *arg2 = 0;
	int ret = 0;

	read_arg1(arg1);
	read_arg2(arg2);

	ret = strcat(arg1, arg2);

	// Push number of results as lua return variable
	lua_pushinteger(L, ret);

	return 1;
}

/**
* Set a breakpoint
*/
int breakpoint(lua_State * L)
{
	void *arg1 = 0, *arg2 = 0;
	char *ptr = 0;
	char *addr = 0;
	char bk = 0;

	read_arg1(arg1);
	read_arg1(arg2);

	/**
	* Make sure destination address is mapped
	*/
	if ((!arg1) || (msync((long int)arg1 & (long int)~0xfff, 4096, 0))) {
		fprintf(stderr, "ERROR: Address %p is not mapped\n", arg1);
		return 0;
	}

	/**
	* Change memory protections to RWX on destionation's page
	*/
	ptr = arg1;
	addr = ((unsigned long int) ptr & (unsigned long int) ~0xfff);
	printf(" ** Setting  BREAKPOINT[%u]  (weigth:%lu)	<", wsh->bp_num + 1, (unsigned long int) arg2);
	info_function(arg1);
	mprotect(addr, sysconf(_SC_PAGE_SIZE), PROT_READ | PROT_WRITE | PROT_EXEC);

	/**
	* Backup byte at destination
	*/
	bk = ptr[0x00];

	/**
	* Write Breakpoint
	*/
	ptr[0x00] = 0xcc;

	/**
	* Save breakpoint informations
	*/
	if (!wsh->bp_num) {
		wsh->bp_array = calloc(1, sizeof(breakpoint_t));
	} else {
		wsh->bp_array = realloc(wsh->bp_array, sizeof(breakpoint_t) * (wsh->bp_num + 1));
	}

	wsh->bp_array[wsh->bp_num].ptr = ptr;
	wsh->bp_array[wsh->bp_num].backup = bk;
	wsh->bp_array[wsh->bp_num].weight = arg2;
	wsh->bp_num++;

	return 0;
}

void declare_func(void *addr, char *name)
{
	lua_pushcfunction(wsh->L, addr);
	lua_setglobal(wsh->L, name);
}

void declare_num(int val, char *name)
{
	lua_pushnumber(wsh->L, val);
	lua_setglobal(wsh->L, name);
}

/**
* Export functions to lua
*/
void declare_internals(void)
{
	unsigned int i;

	/**
	* Create definitions for internal functions
	*/
	for(i=0;i<sizeof(exposed)/sizeof(tuple_t);i++){
		declare_func(exposed[i].addr, exposed[i].name);	// Declare function within Lua
	}

	declare_num(wsh->bp_points, "bp_points");

	/**
	* Expose PRNG seed to Lua: wsh_seed is the value from -s,
	* wsh_seed_set is 1 if -s was passed (so scripts can distinguish
	* "no seed" from "seed=0").
	*/
	declare_num(wsh->opt_seed, "wsh_seed");
	declare_num(wsh->opt_seed_set, "wsh_seed_set");

	/**
	* Create a wrapper functions for other internal functions
	*/
	char *luacmd = calloc(1, 1024);
	snprintf(luacmd, 1023, "function %s (a, b, c, d, e, f, g, h) j,k = libcall(%s, a, b, c, d, e, f, g, h); return j, k; end\n", "hexdump", "lhexdump");
	luabuff_append(luacmd);
	memset(luacmd, 0x00, 1024);
	snprintf(luacmd, 1023, "function %s (a, b, c, d, e, f, g, h) j,k = libcall(%s, a, string.len(a), c, d, e, f, g, h); return j, k; end\n", "hex", "lhexdump");
	luabuff_append(luacmd);
	memset(luacmd, 0x00, 1024);
	snprintf(luacmd, 1023, "function %s (a, b, c, d, e, f, g, h) j,k = libcall(%s, a, b, c, d, e, f, g, h); return j, k; end\n", "execlib", "lexeclib");
	luabuff_append(luacmd);
	memset(luacmd, 0x00, 1024);
	snprintf(luacmd, 1023, "function %s (a, b, c, d, e, f, g, h) j,k = libcall(%s, a, b, c, d, e, f, g, h); return j, k; end\n", "disasm", "ldisasm");
	luabuff_append(luacmd);
	memset(luacmd, 0x00, 1024);
	snprintf(luacmd, 1023, "function %s (a, b, c, d, e, f, g, h) j,k = libcall(%s, a, b, c, d, e, f, g, h); return j, k; end\n", "deref", "lderef");
	luabuff_append(luacmd);
	memset(luacmd, 0x00, 1024);
	snprintf(luacmd, 1023, "function %s (a, b, c, d, e, f, g, h) j,k = libcall(%s, a, b, c, d, e, f, g, h); return j, k; end\n", "strace", "lstrace");
	luabuff_append(luacmd);
	memset(luacmd, 0x00, 1024);
	snprintf(luacmd, 1023, "function %s (a, b, c, d, e, f, g, h) j,k = libcall(%s, a, b, c, d, e, f, g, h); return j, k; end\n", "script", "lscript");	
	luabuff_append(luacmd);
	free(luacmd);
}


int set_alloc_opt(void)
{
	setenv("LIBC_FATAL_STDERR_", "yes", 1);
#ifdef __GLIBC__
	mallopt(M_CHECK_ACTION, 3);
#endif
	return 0;
}

/**
* Generate a core file
*/
int gencore(lua_State * L)
{
	enable_core(L);
	if(!fork()){
		kill(getpid(), SIGQUIT);
	}

	return 0;
}

/**
* Disable core files generation
*/
int disable_core(lua_State * L)
{

	int err = 0;

	errno = 0;
#ifdef __linux__
	err = prctl(PR_SET_DUMPABLE, (long)0);

	if(err){
		printf("ERROR: prctl() %s\n", strerror(errno));
	}
#else
	(void)err;		/* PR_SET_DUMPABLE is Linux-only */
#endif

	return 0;
}

/**
* Enable core files generation
*/
int enable_core(lua_State * L)
{
	int err = 0;
	errno = 0;

#ifdef __linux__
	err = prctl(PR_SET_DUMPABLE, (long)1);
	if(err){
		printf("ERROR: prctl() %s\n", strerror(errno));
	}
#else
	(void)err;		/* PR_SET_DUMPABLE is Linux-only */
#endif

	return 0;
}

/**
* Location of wsh's Lua scripts (json.lua, INDEX, ...).
* Precedence: -S/--scripts <dir>, then $WSH_SCRIPTS, then WSH_SCRIPTS_DIR
* (compile time, default /usr/share/wcc/scripts). Lets wsh run from a
* build tree or a home directory, without root and without "make install".
*/
#ifndef WSH_SCRIPTS_DIR
#define WSH_SCRIPTS_DIR "/usr/share/wcc/scripts"
#endif

static char *wsh_scripts_opt = NULL;	/* set by -S/--scripts */

static const char *wsh_scripts_dir(void)
{
	char *e = NULL;

	if (wsh_scripts_opt) {
		return wsh_scripts_opt;
	}
	e = getenv("WSH_SCRIPTS");
	if (e && *e) {
		return e;
	}
	return WSH_SCRIPTS_DIR;
}

static void wsh_script_path(char *buf, size_t len, const char *name)
{
	snprintf(buf, len, "%s/%s", wsh_scripts_dir(), name);
}

/**
* Expose the scripts directory to Lua: global wsh_scripts_dir, and
* "<dir>/?.lua" prepended to package.path so require() finds the scripts.
*/
static void wsh_export_scripts_dir(void)
{
	lua_State *L = wsh->L;
	const char *old = NULL;

	lua_pushstring(L, wsh_scripts_dir());
	lua_setglobal(L, "wsh_scripts_dir");

	lua_getglobal(L, "package");
	if (lua_istable(L, -1)) {
		lua_getfield(L, -1, "path");
		old = lua_tostring(L, -1);
		lua_pushfstring(L, "%s/?.lua;%s", wsh_scripts_dir(), old ? old : "");
		lua_setfield(L, -3, "path");
		lua_pop(L, 1);	// old path
	}
	lua_pop(L, 1);	// package
}

/**
* Load json.lua from the scripts directory into the global "json".
* Called from wsh_getopt() once -S has been parsed.
*/
static void wsh_load_json(void)
{
	char path[PATH_MAX];
	int status = 0;

	wsh_script_path(path, sizeof(path), "json.lua");

	status = luaL_loadfile(wsh->L, path);
	if (status == LUA_OK) {
		status = lua_pcall(wsh->L, 0, 1, 0);
	}
	if (status != LUA_OK) {
		fprintf(stderr, "Warning: Could not load JSON library: %s\n", lua_tostring(wsh->L, -1));
		lua_pop(wsh->L, 1);  // Remove error message
		fprintf(stderr, "JSON-defined structures will not be readily available.\n");
		fprintf(stderr, "To enable: ensure %s exists and is readable (see -S/--scripts and WSH_SCRIPTS)\n", path);
		return;
	}
	lua_setglobal(wsh->L, "json");

	if (wsh->opt_verbose) {
		printf("JSON library loaded - struct2c() available!\n");
	}
}

int wsh_init(void)
{
	int status = 0;

	set_sighandlers();

	// create context
	wsh = calloc(1, sizeof(wsh_t));

	// Per-call timeout (seconds) for libcall(): WSH_TIMEOUT overrides the
	// default of 3, which is too short on slow targets.
	{
		char *t = getenv("WSH_TIMEOUT");
		int tv = t ? atoi(t) : 0;
		wsh_call_timeout = (tv > 0) ? (unsigned int)tv : 3;
	}

	// test if we're reading a script from stdin
	test_stdin();

	// create lua state
	wsh->L = luaL_newstate();	/* Create Lua state variable */

	// make sure version of lua matches
	luaL_checkversion(wsh->L);

	luaL_openlibs(wsh->L);	/* Load Lua libraries */

	// Declare internal functions
	declare_internals();

	// Load indirect functions
	load_indirect_functions(wsh->L);

	// Default is to disable core files
//	disable_core(wsh->L);

	// Set malloc options
	set_alloc_opt();

	// Set process name (prctl is Linux-only; harmless to skip elsewhere)
#ifdef __linux__
	prctl(PR_SET_NAME,"wsh",NULL,NULL,NULL);
#endif

	// Register disassembler functions
	init_multiarch_support();

	// Initialize lua2c()
	init_lua2c(wsh->L);

	// Initialize struct2c()
	init_struct2c(wsh->L);

	// json.lua is loaded by wsh_getopt(), once -S/--scripts is known.

	return status;
}

static char *lua_strerror(int err)
{
	switch (err) {
	case 1:
		return "Lua Yield";
	case 2:
		return "Runtime Error";
	case 3:
		return "Synthax Error";
	case 4:
		return "Memory Error";
	case 5:
		return "Fatal Error";
	default:
		return "Unknown Error";
	};

	return NULL;		// Never reached
}

/**
* Run a lua script
*/
int run_script(char *name)
{
	char myerror[200];
	int err = 0;

	if(!name){ return -1;}

	if(wsh->opt_verbose){
		printf("  * Running lua script %s\n", name);
	}

	memset(myerror, 0x00, 200);
	err = 0;
	if ((err = luaL_loadfile(wsh->L, name)) != 0) {	/* Load but don't run the Lua script */
		snprintf(myerror, 199, "error %d : %s", err, lua_strerror(err));
		fprintf(stderr, "luaL_loadfile() failed for script %s (%s)\n", name, lua_tostring(wsh->L, -1) ? lua_tostring(wsh->L, -1) : myerror);	/* Error out if file can't be read */
		lua_pop(wsh->L, 1);	// pop error message
		return -1;
	}
	if (wsh->opt_verbose) {
		printf("  * Running lua script %s\n", name);
	}

	memset(myerror, 0x00, 200);

	if (lua_pcall(wsh->L, 0, 0, 0)) {	/* Run the loaded Lua script */
		fprintf(stderr, "WARNING: lua_pcall() failed with %s, for: %s\n",lua_tostring(wsh->L, -1), name);	/* Error out if Lua file has an error */
		lua_pop(wsh->L, 1);	// pop error message from the stack 
	}
	lua_settop(wsh->L, 0);	// remove eventual returns 

	return 0;
}

/**
* Verify ELF signature in a binary
*/
unsigned int read_elf_sig(char *fname, struct stat *sb)
{
	int fd = 0;
	char sig[5];
	char validelf[4] = "\177ELF";
	if (sb->st_size < MIN_BIN_SIZE) {
		return 0;	// Failure
	}
	fd = open(fname, O_RDONLY);
	if (fd < 0) {
		perror("open");
		return 0;
	}
	memset(sig, 0x00, 5);
	read(fd, sig, 4);
	close(fd);

	return strncmp(sig, validelf, 4) ? 0 : 1;
}

/**
* Verify ar archive signature in a binary
*/
unsigned int read_archive_sig(char *fname, struct stat *sb)
{
	int fd = 0;
	char sig[10];

	if (sb->st_size < 20) {
		return 0;	// Failure
	}
	fd = open(fname, O_RDONLY);
	if (fd < 0) {
		perror("open");
		return 0;
	}
	memset(sig, 0x00, 10);
	read(fd, sig, 10);
	close(fd);

	return strncmp(sig, "!<arch>", 7) ? 0 : 1;
}


/**
* Execute default internal scripts
*/
int exec_default_scripts(void)
{
	char index[PATH_MAX];
	int err = 0;

	wsh_script_path(index, sizeof(index), "INDEX");

	if ((err =luaL_loadfile(wsh->L, index)) != 0) {
		printf("ERROR: %s in script %s (%s)\n", lua_strerror(err), index, lua_tostring(wsh->L, -1));
		printf("Hint: point -S/--scripts or WSH_SCRIPTS at wsh's scripts directory\n");
		fatal_error(wsh->L, "luaL_loadfile() failed");
	}
	if(lua_pcall(wsh->L, 0, 0, 0)){
		fprintf(stderr, "WARNING: lua_pcall() failed with %s\n",lua_tostring(wsh->L, -1));
	}

	return 0;
}


int load_home_user_file(char *fname)
{
	char pathname[255];
	struct stat sb;
	int err = 0;

	memset(pathname, 0x00, 255);

	if(!getenv("HOME")){
		printf("WARNING: HOME environment variable not set : skipping %s file", fname);
		return -1;
	}

	snprintf(pathname, 254, "%s/%s", getenv("HOME"), fname);

	if (stat(pathname, &sb) == -1) {
		if(wsh->opt_verbose){
			printf("WARNING: %s file not found\n", pathname);
		}
		errno = 0;
		return -1;
	}

	if(wsh->opt_verbose){
		printf("  * Running user startup script %s\n", pathname);
	}

	// load file from home user directory if present
	err = 0;
	if ((err = luaL_loadfile(wsh->L, pathname)) != 0) {
		printf("WARNING: %s while running startup script %s (%s)\n", lua_strerror(err), pathname, lua_tostring(wsh->L, -1));
	}

	if(lua_pcall(wsh->L, 0, 0, 0)){
		fprintf(stderr, "WARNING: lua_pcall() failed with %s\n",lua_tostring(wsh->L, -1));
	}

	return 0;
}


/**
* Load .wsh_profile script if it exists
* We search for it in the directory
* corresponding to environment variable HOME
*/
int load_profile(void)
{
	load_home_user_file(DEFAULT_WSH_PROFILE);
	return 0;
}

/**
* Load .wshrc script if it exists
* We search for it in the directory
* corresponding to environment variable HOME
*/
int load_wshrc(void)
{
	load_home_user_file(DEFAULT_WSHRC);
	return 0;
}

/**
* Run a lua shell/script
*/
int wsh_run(void)
{
	struct script_t *s = 0;
	unsigned int scriptcount = 0;

	DL_COUNT(wsh->scripts, s, scriptcount);

	read_maps(getpid());
	parse_link_map_dyn((struct link_map *)wsh->mainhandle);
	parse_link_vdso();

	// Command-line load path ("wsh <binary>") scans symbols here rather than
	// via rescan(); merge the target's on-disk .symtab so its file-local
	// globals get names too.
	load_target_symtab();

	/**
	* run internal lua buffers
	*/
	exec_luabuff();

	if (wsh->opt_verbose) {
		printf(" -- Running startup lua scripts\n");
	}

	/**
	* Execute default internal scripts
	*/
	exec_default_scripts();

	/**
	* load .wshrc if present
	*/
	load_wshrc();

	/**
	* Run all the scripts specified in the command line
	*/
	if (wsh->opt_verbose) {
		printf(" -- %u user scripts in queue\n", scriptcount);
	}

	script_t *ss, *stmp;
	DL_FOREACH_SAFE(wsh->scripts, ss, stmp) {
		run_script(ss->name);
	}

	/**
	* Execute -e "code" string if provided
	*/
	if (wsh->opt_exec) {
		if (wsh->opt_verbose) {
			printf(" -- Executing: %s\n", wsh->opt_exec);
		}
		int estatus = luaL_dostring(wsh->L, wsh->opt_exec);
		if (estatus != LUA_OK) {
			fprintf(stderr, "Error in -e: %s\n", lua_tostring(wsh->L, -1));
			lua_pop(wsh->L, 1);
		}
		free(wsh->opt_exec);
		wsh->opt_exec = NULL;
		_Exit(estatus == LUA_OK ? 0 : 1);
	}

	/**
	* Run a lua shell
	*/
	if (!tcgetattr(STDIN_FILENO, &wsh_tty)) {
		wsh_tty_saved = 1;
	}
	if (!sigsetjmp(wsh->longjmp_ptr_high, 1)){ // This is executed only the first time // save stack context + signals
		wsh_jmp_high_ok = 1;
		run_shell(wsh->L);
	}else{
		// Any libcall() that was running has been abandoned
		wsh_jmp_ok = 0;
		wsh_in_call = 0;
		wsh_in_post = 0;
		wsh->in_fault = 0;
		if(wsh->longjmp_ptr_high_cnt++ < 3){
			printf("RESTORING FROM SANE STACK STATE (%u/3)\n", wsh->longjmp_ptr_high_cnt);
			run_shell(wsh->L);
		}else{
			printf("\n%s[FATAL]\tInterrupted too many times : exiting%s\n",RED,NORMAL);
			_Exit(EXIT_FAILURE);
		}
	}

	wsh_jmp_high_ok = 0;
	lua_close(wsh->L);	/* Clean up, free the Lua state var */
	return 0;

}


int add_script_arguments(int argc, char **argv, unsigned int i)
{
	unsigned int j = 0;

	if (i >= (unsigned int)argc) {
		return -1;
	}			// Should not happen

	wsh->script_argnum = argc - i;

	wsh->script_args = calloc(sizeof(void *), argc);

	for (j = 0; j < wsh->script_argnum; j++) {
		wsh->script_args[j] = strdup(argv[j + i]);
		if(wsh->opt_verbose){
			printf("argument[%u]: %s\n", j, wsh->script_args[j]);
		}
	}
	return wsh->script_argnum;
}

/**
* Add a script to the execution queue
*/
int add_script_exec(char *name)
{
	struct script_t *s;

	s = calloc(1, sizeof(struct script_t));
	s->name = strdup(name);
	DL_APPEND(wsh->scripts, s);

	return 0;
}

/**
* Add a binary to the list of binaries to preload
*/
int add_binary_preload(char *name)
{
	struct preload_t *p;

	p = calloc(1, sizeof(struct preload_t));
	p->name = strdup(name);
	DL_APPEND(wsh->preload, p);

	return 0;
}

/**
* Turn a static library into a dynamic library
*/
char *ar2lib(char *name)
{
	char cmd[1024];
	char *tmp_dirname = 0;

	/**
	* Create temporary directory under /tmp/
	*
	* NOTE: The directory name written to is predictable.
	*/
	tmp_dirname = calloc(20, 1);
	snprintf(tmp_dirname, 19, "/tmp/.wsh-%u", getpid());
	if(mkdir(tmp_dirname, 0700)){
		fprintf(stderr, "ERROR : mkdir(%s, ...) %s\n", tmp_dirname, strerror(errno));
		return NULL;
	}

	// Recompile static library as dynamic library
	memset(cmd, 0x00, 1024);
	snprintf(cmd, 1023, "gcc -Wl,--whole-archive %s -Wl,--no-whole-archive  -o /tmp/.wsh-%u/%s.so -shared -rdynamic -ggdb -g3", name, getpid(), basename(name));
	system(cmd);

	memset(cmd, 0x00, 1024);
	snprintf(cmd, 1023, "/tmp/.wsh-%u/%s.so", getpid(), basename(name));

	if(wsh->opt_verbose){
		printf(" -- relinked static library (ar archive) %s into dynamic shared library %s\n", name, cmd);	
	}
	return strdup(cmd);
}

/**
* Attempt to patch a ET_EXEC binary as ET_DYN,
* making it suitable for use with dlopen()
*/
int attempt_to_patch(char *libname)
{
	struct stat sb;
	int fdin = 0, fdout = 0;
	unsigned int copied = 0;
	char *tmp_dirname = 0;
	char *outlib = 0;

	/**
	* Verify file exists
	*/
	if (stat(libname, &sb) == -1) {
		if(wsh->opt_verbose){
			printf("WARNING: %s file not found\n", libname);
		}
		return 0; // Fail
	}

	fdin = open(libname, O_RDONLY, 0700);
	if (fdin < 0) {
		fprintf(stderr, "ERROR : open(%s, O_RDONLY) %s\n", libname, strerror(errno));
		return 0; // Fail
	}

	/**
	* Create temporary directory under /tmp/
	*
	* NOTE: The directory name written to is predictable. Bug ?
	*/
	tmp_dirname = calloc(20, 1);
	snprintf(tmp_dirname, 19, "/tmp/.wsh-%u", getpid());
	if(mkdir(tmp_dirname, 0700)){
		fprintf(stderr, "ERROR : mkdir(%s, ...) %s\n", tmp_dirname, strerror(errno));
	}

	/**
	* Open destination file
	*/

	outlib = calloc(1, 300);
	snprintf(outlib, 299, "/%s/%s", tmp_dirname, basename(libname));

	printf(" ** libifying %s to %s (%lu bytes)\n", libname, outlib, sb.st_size);

	fdout = open(outlib, O_RDWR|O_CREAT|O_TRUNC, 0700);
	if (fdout < 0) {
		fprintf(stderr, "ERROR : open(%s, O_RDWR) %s\n", outlib, strerror(errno));
		return 0; // Fail
	}

	/**
	* Copy binary under newly created directory, with Zero copy data (sendfile())
	*/
#ifdef __linux__
	copied = sendfile(fdout, fdin, 0, sb.st_size);
#else
	/* Linux file->file sendfile() has no portable equivalent (FreeBSD's is
	 * socket-only, different ABI), so copy with a plain read/write loop. */
	{
		char cpbuf[65536];
		ssize_t r, w;
		char *p;
		copied = 0;
		while ((r = read(fdin, cpbuf, sizeof(cpbuf))) > 0) {
			for (p = cpbuf; r > 0; p += w, r -= w, copied += w) {
				if ((w = write(fdout, p, r)) <= 0) { copied = -1; break; }
			}
			if (copied < 0) break;
		}
		if (r < 0) copied = -1;
	}
#endif
	if(copied != sb.st_size){
		fprintf(stderr, "ERROR: sendfile(); Copy failed: %s\n", strerror(errno));
		return 0; // Fail
	}

	close(fdin);
	close(fdout);

	/**
	* Patch ET_EXEC into ET_DYN
	*/
	mk_lib(outlib, 1, 1, 1, 0);

	if(wsh->libified++ != 0){
		printf("\n\n Libifying more than one (ET_EXEC) ELF per process may lead to crashes...\n\n");
	}

	return dlopen(outlib, wsh->opt_global ? RTLD_NOW | RTLD_GLOBAL : RTLD_NOW);
}


/**
* Do load a shared binary into the address space
*/
struct link_map *do_loadlib(char *libname)
{
	struct link_map *handle = 0;

	if((!libname)||(!strlen(libname))){
		printf("ERROR: missing name of binary to load\n");
		return 0;
	}

	if (wsh->opt_verbose) {
		printf("  * Loading %s\n", libname);
	}

	// Record this as the current globals-tracing target (default scope).
	// Sections carry the full resolved path as libname; keep the basename so a
	// loadbin("./foo") still matches the "foo" the loader records.
	if (wsh->globals_target_lib) {
		free(wsh->globals_target_lib);
	}
	{
		char *base = strrchr(libname, '/');
		wsh->globals_target_lib = strdup(base ? base + 1 : libname);
	}

	handle = dlopen(libname, wsh->opt_global ? RTLD_NOW | RTLD_GLOBAL : RTLD_NOW);
	if (!handle) {
		fprintf(stderr, "WARNING: dlopen() %s \n", dlerror());

		// attempt to patch binary as ET_DYN if was ET_EXEC
		if (wsh->opt_userland_load) {
			handle = 0;		
		}else{
			handle = attempt_to_patch(libname);
		}
		if (!handle) {
			if (!wsh->opt_userland_load) {
				fprintf(stderr, "ERROR: dlopen() of patched file! %s \n", dlerror());
			}
			userland_load_binary(libname);
			wsh->userland_loaded = 1;
			return 0;
		}else{
			printf(" ** loading of libified binary succeeded\n");
		}
	}

	if ((wsh->opt_verbose)&&(handle)) {
		printf("  * Base address: %p\n", (void *) handle->l_addr);
	}

	dlerror();			// Clear any existing load error
	wsh->mainhandle = handle;	// Last loaded object is always the new handle
	return handle;
}

/**
* Load all preload libraries
*/
int wsh_loadlibs(void)
{
	struct preload_t *p = 0, *tmp = 0;
	unsigned int count = 0;

	DL_COUNT(wsh->preload, p, count);

	if (wsh->opt_verbose) {
		printf(" -- Preloading %u binaries\n", count);
	}

	DL_FOREACH_SAFE(wsh->preload, p, tmp) {
		do_loadlib(p->name);
	}

	return 0;
}

/**
* Parse command line
*/
int wsh_getopt(int argc, char **argv)
{
	const char *short_opt = "hqvVxgups:e:S:";
	int count = 0;
	struct stat sb;
	int c = 0, i = 0;
	int show_version = 0;

	struct option long_opt[] = {
		{"help", no_argument, NULL, 'h'},
		{"args", no_argument, NULL, 'x'},
		{"quiet", no_argument, NULL, 'q'},
		{"global", no_argument, NULL, 'g'},
		{"verbose", no_argument, NULL, 'v'},
		{"version", no_argument, NULL, 'V'},
		{"userland", no_argument, NULL, 'u'},
		{"pagination", no_argument, NULL, 'p'},
		{"seed", required_argument, NULL, 's'},
		{"exec", required_argument, NULL, 'e'},
		{"scripts", required_argument, NULL, 'S'},
		{NULL, 0, NULL, 0}
	};

	wsh->opt_hollywood = 1;	// Set sane default

	wsh->selflib = realpath("/proc/self/exe", 0);

	/**
	* "-x" / "--args" ends wsh's own arguments: everything after it belongs to
	* the script. Locate it first and only let getopt_long() see what comes
	* before it, so getopt's argv permutation never touches script arguments.
	*/
	/**
	* "-x" stops option parsing (as it always did, e.g. "wsh -x script.wsh"):
	* the arguments after it are still classified -- existing ELF files and ar
	* archives are preloaded, other existing files are run as scripts, and the
	* first argument that is not a file starts the script arguments. So any of
	*   wsh -x script.wsh libc.so.6
	*   wsh libc.so.6 -x script.wsh
	*   wsh script.wsh libc.so.6 -x arg1 arg2
	* work. A SECOND "-x" is an explicit separator: everything after it is a
	* script argument even if it names an existing file.
	* getopt_long() only sees what precedes the first "-x", so its argv
	* permutation never moves script or binary arguments across it.
	*/
	int argc_opts = argc;
	for (i = 1; i < argc; i++) {
		if ((!strcmp(argv[i], "-x")) || (!strcmp(argv[i], "--args"))) {
			argc_opts = i;
			break;
		}
	}

	while ((c = getopt_long(argc_opts, argv, short_opt, long_opt, NULL)) != -1) {
		count++;
		switch (c) {
		case -1:	/* no more arguments */
		case 0:
			break;

		case 'h':
			wsh_usage(argv[0]);
			_Exit(EXIT_SUCCESS);
			break;

		case 'g':
			wsh->opt_global = 1;
			break;

		case 'p':
			wsh->opt_pagination = 1;
			break;

		case 'q':
			wsh->opt_quiet = 1;
			break;

		case 'v':
			wsh->opt_verbose = 1;
			break;

		case 'V':	// deferred until -S is parsed, so -V shows the scripts dir in use
			show_version = 1;
			break;

		case 'S':
			if (stat(optarg, &sb) || !S_ISDIR(sb.st_mode)) {
				fprintf(stderr, "%s: -S/--scripts: %s is not a directory\n", argv[0], optarg);
				_Exit(EXIT_FAILURE);
			}
			free(wsh_scripts_opt);
			wsh_scripts_opt = realpath(optarg, NULL);
			if (!wsh_scripts_opt) {
				wsh_scripts_opt = strdup(optarg);
			}
			break;

		case 'u':
			wsh->opt_userland_load = 1;
			break;

		case 's':
			wsh->opt_seed = (unsigned int)strtoul(optarg, NULL, 0);
			wsh->opt_seed_set = 1;
			break;

		case 'e':
			wsh->opt_exec = strdup(optarg);
			break;

		case 'x':	// only reachable when grouped, e.g. "-vx": legacy "stop parsing options"
			goto nomoreargs;
			break;

		default:
			fprintf(stderr, "%s: invalid option -- %c\n", argv[0], c);
			fprintf(stderr, "Try `%s --help' for more information.\n", argv[0]);
			_Exit(EXIT_FAILURE);
		};
	};

nomoreargs:

	if (show_version) {
		wsh_print_version();
		_Exit(EXIT_SUCCESS);
	}

	// Scripts directory is now final: expose it to Lua and load json.lua.
	// Done before the "no file argument" early return below.
	wsh_export_scripts_dir();
	wsh_load_json();

	// Export seed to Lua AFTER getopt (declare_internals runs before getopt,
	// so the initial declare_num values are 0). Done before the "no file
	// argument" early return so that "wsh -s N" alone also exports it.
	if (wsh->opt_seed_set) {
		lua_pushinteger(wsh->L, wsh->opt_seed);
		lua_setglobal(wsh->L, "wsh_seed");
		lua_pushinteger(wsh->L, 1);
		lua_setglobal(wsh->L, "wsh_seed_set");
	}

	/**
	* File arguments start at optind -- NOT at (number of options + 1).
	* Options can take an argument (-e code, -s seed) and short options can
	* be grouped (-vvv), so counting getopt_long() returns does not locate
	* argv slots. The old "count + 1" made e.g.
	*   wsh libc.so.6 -e "code"   and   wsh libc.so.6 -vvv
	* skip the binary entirely ("Preloading 0 binaries").
	* GNU getopt_long() has permuted argv[1..argc_opts) so that all
	* non-option arguments now sit, in order, at argv[optind..argc_opts).
	*/
	if ((optind >= argc_opts) && (argc_opts >= argc)) {
		return 0;	// no file argument
	}

	if (wsh->opt_verbose) {
		printf(" -- Parsing command line\n");
	}

	for (i = optind; i < argc; i++) {

		if (i == argc_opts) {		// the "-x" that ended option parsing:
			continue;		// keep classifying what follows
		}

		if (!strncmp(argv[i], "-x", strlen(argv[i]))) {	// Is this an argument stopper ?
			// Every remaining argument is a script argument
			add_script_arguments(argc, argv, i + 1);
			break;
		} else if (!strncmp(argv[i], "-e", 2) && i + 1 < argc) {
			// -e "code" after -x: store for post-script execution
			wsh->opt_exec = strdup(argv[i + 1]);
			i++;	// skip the code argument
			continue;
		} else if (!stat(argv[i], &sb)) {	// file exists. Determine if this is a binary or a script
			if (read_elf_sig(argv[i], &sb)) {		// Process as ELF file
				if (wsh->opt_verbose) {
					printf("  * User binary %s\n", argv[i]);
				}
				add_binary_preload(argv[i]);
			}else if (read_archive_sig(argv[i], &sb)) {	// Process as ar archive
				if (wsh->opt_verbose) {
					printf("  * ar archive %s\n", argv[i]);
				}
				add_binary_preload(ar2lib(argv[i]));
			} else {					// Process as a script
				if (wsh->opt_verbose) {
					printf("  * User script %s\n", argv[i]);
				}
				add_script_exec(argv[i]);
			}
		} else {	// Every remaining argument is a script argument
			add_script_arguments(argc, argv, i);
			break;
		}
	}

	// Load user profile
	load_profile();

	return 0;
}

/**
* Print software version
*/
int wsh_print_version(void)
{
	printf("%s version:%s\n", WNAME, WVERSION);
	printf("scripts: %s\n", wsh_scripts_dir());
	fflush(stdout);	/* -V may be piped; _Exit() after this won't flush stdio */
	return 0;
}

/**
* Print usage
*/
int wsh_usage(char *name)
{
	printf("Usage: %s [script] [-h|-q|-v|-V|-g|-s seed|-e code|-S dir] [binary1] [binary2] ... [-x [script_arg1] [script_arg2] ...]\n", name);
	printf("\n");
	printf("Options:\n\n");
	printf("    -x, --args                Optional script argument separator\n");
	printf("    -q, --quiet               Display less output\n");
	printf("    -p, --pagination          Use pagination in outputs\n");
	printf("    -v, --verbose             Display more output\n");
	printf("    -g, --global              Bind symbols globally\n");
	printf("    -s, --seed <N>            PRNG seed for deterministic fuzzing\n");
	printf("    -e, --exec \"code\"          Evaluate Lua code after scripts, then exit\n");
	printf("    -u, --userland-load       Force use userland loader\n");
	printf("    -S, --scripts <dir>       Lua scripts directory (default: $WSH_SCRIPTS, else %s)\n", WSH_SCRIPTS_DIR);
	printf("    -V, --version             Display version and build, then exit\n");
	printf("\n");
	printf("Script:\n\n");
	printf("    If the first argument is an existing file which is not a known binary file format,\n");
	printf("    it is assumed to be a lua script and gets executed.\n");
	printf("\n");
	printf("Binaries:\n\n");
	printf("    Any binary file name before the -x tag gets loaded before running the script.\n");
	printf("    The last binary loaded is the main binary analyzed.\n");
	printf("\n");
	fflush(stdout);	/* -h may be piped; _Exit() after this won't flush stdio */
	return 0;
}


int teletype(lua_State * L)
{
	char *str = 0;
	unsigned int i = 0;

	read_arg1(str);
	printf("%s", GREEN);
	fflush(stdout);
	for(i = 0; i < strlen(str); i++){
		printf("%c", str[i] & 0xff);
		usleep(10000);
		fflush(stdout);
	}
	printf("%s", NORMAL);
	printf("\n");
	fflush(stdout);
	return 0;
}


/***** Mapping of buffers *****/


/**
* string res rawmemread(addr, len)
*
* Read len bytes at address addr and return them as a lua string.
*/
int rawmemread (lua_State *L) {
	char *addr = 0;
	size_t len = 0;
	read_arg1(addr);
	read_arg2(len);

	if(addr == NULL){ return 0; }
	if((unsigned long int)addr < 4096){ return 0; }	// 1st page detection

	lua_pushlstring(L, addr, len);
	return 1;
}

/**
* int written rawmemwrite(addr, data, len)
*
* Raw write to addr of len bytes of data
* returns number of bytes written.
*/
int rawmemwrite (lua_State *L) {
	char *addr = 0;
	char *data = 0;
	size_t len = 0;
	read_arg1(addr);
	read_arg2(data);
	read_arg3(len);

	if(addr == NULL){ return 0; }
	if((unsigned long int)addr < 4096){ printf("ERROR: Write to first page forbidden\n"); return 0; }	// 1st page detection

	memmove(addr, data, len);
	lua_pushinteger(L, len);
	return 1;
}

/**
* Returns a string, from an address passed as argument.
*/
int rawmemstr (lua_State *L) {
	char *addr = 0;
	read_arg1(addr);

	if(addr == NULL){ return 0; }
	if((unsigned long int)addr < 4096){ printf("ERROR: Read first page forbidden\n"); return 0; }	// 1st page detection

	lua_pushstring(L, addr);
	return 1;
}

/**
* Display memory usage.
*/
int rawmemusage (lua_State *L) {
	struct rusage usage;
	getrusage(RUSAGE_SELF,&usage);

	printf("  %s, %li\n",  " maximum resident set size "    , usage.ru_maxrss  );
	printf("  %s, %li\n",  " page reclaims "                , usage.ru_minflt  );
	printf("  %s, %li\n",  " block input operations "       , usage.ru_inblock );
	printf("  %s, %li\n",  " block output operations "      , usage.ru_oublock );
	printf("  %s, %li\n",  " voluntary context switches "   , usage.ru_nvcsw   );
	printf("  %s, %li\n",  " involuntary context switches " , usage.ru_nivcsw  );

	printf("Memory usage: %ld Kb\n",usage.ru_maxrss);
	lua_pushinteger(L, usage.ru_maxrss);
	return 1;
}

/**
* int addr rawmemaddr(obj)
*
* Return the address in memory of the object passed as argument.
* Or returns an address itself if an address is given as argument.
*/
int rawmemaddr(lua_State *L) {
	unsigned long int len = 0;
	read_arg1(len);

	lua_pushinteger(L, len);
	return 1;
}

/**
* int rawmemstrlen(addr)
* Returns the length of a string passed as argument
*/
int rawmemstrlen(lua_State *L) {
	char *addr = 0;
	read_arg1(addr);

	lua_pushinteger(L, strlen(addr));
	return 1;
}

/**
* int wrptr(addr, data, len)
*
* returns number of bytes written.
*/

int wrptr (lua_State *L) {
	char *data = 0;
	size_t offset = 0;
	char *ptr = 0;
	read_arg1(data);
	read_arg2(offset);
	read_arg3(ptr);

	if(data == NULL){ return 0; }
	if((unsigned long int)data < 4096){ printf("ERROR: Write to first page forbidden\n"); return 0; }	// 1st page detection

	data[offset] = ptr;
	lua_pushinteger(L, data);
	return 1;
}

/**
* Set default environment variables in constructor
*/

__attribute__((constructor))
static void initialize_wsh() {
//	printf("init\n");
	setenv("LIBC_FATAL_STDERR_", "1", 1);
	setenv("MALLOC_CHECK_", "3", 1);
}

/**
* Get a pointer to a variable
*/
int getptr(lua_State * L)
{
	char *vname = 0;

	read_arg1(vname);
	if(!vname){
		printf("ERROR: missing name of variable\n");
		return 0;
	}

	lua_pushlightuserdata(L, vname);

	return 1;
}

/**
* Create a pointer to a variable
*/
int mkptr(lua_State * L)
{
	char *vname = 0;
	char **newptr = 0;

	read_arg1(vname);
	if(!vname){
		printf("ERROR: missing name of variable\n");
		return 0;
	}

	newptr = calloc(1, sizeof(char*));
	newptr[0] = vname;

	lua_pushinteger(L, newptr);

	return 1;
}


/**
* lua2c() - Convert Lua arrays to C arrays
*/


/**
* Garbage collection - cleanup when Lua GC runs
*/
static int carray_gc(lua_State *L)
{
	carray_t *carr = (carray_t *) luaL_checkudata(L, 1, CARRAY_META);
	if (carr->data) {
		if (carr->type == CARRAY_CHARPTR) {
			// Free individual strings first
			char **strings = (char **) carr->data;
			for (size_t i = 0; i < carr->length; i++) {
				if (strings[i]) {
					free(strings[i]);
				}
			}
		}
		free(carr->data);
		carr->data = NULL;
	}
	return 0;
}

/**
* Array indexing and method dispatch: carray[index] or carray.method
*/
static int carray_index(lua_State *L)
{
	carray_t *carr = (carray_t *) luaL_checkudata(L, 1, CARRAY_META);

	lua_Integer index = 0;
	int is_numeric = 0;

	// Try to get numeric index (handles both numbers and numeric strings)
	if (lua_isinteger(L, 2)) {
		index = lua_tointeger(L, 2);
		is_numeric = 1;
	} else if (lua_isnumber(L, 2)) {
		index = lua_tointeger(L, 2);
		is_numeric = 1;
	} else if (lua_isstring(L, 2)) {
		const char *key = lua_tostring(L, 2);

		// Try to convert string to number
		char *endptr;
		long num = strtol(key, &endptr, 10);
		if (*endptr == '\0' && endptr != key) {
			// Successfully converted string to number
			index = num;
			is_numeric = 1;
		} else {
			// Not a number, treat as method name
			if (strcmp(key, "ptr") == 0) {
				lua_pushcfunction(L, carray_ptr);
				return 1;
			} else if (strcmp(key, "debug") == 0) {
				lua_pushcfunction(L, print_array);
				return 1;
			}
			lua_pushnil(L);
			return 1;
		}
	}

	if (!is_numeric) {
		lua_pushnil(L);
		return 1;
	}
	// Use 0-based indexing (C-style) - no conversion needed
	if (index < 0 || (size_t) index >= carr->length) {
		lua_pushnil(L);
		return 1;
	}

	switch (carr->type) {
	case CARRAY_CHARPTR:{
			char **strings = (char **) carr->data;
			if (strings[index]) {
				lua_pushstring(L, strings[index]);
			} else {
				lua_pushnil(L);
			}
			break;
		}
	case CARRAY_INT:{
			int *ints = (int *) carr->data;
			lua_pushinteger(L, ints[index]);
			break;
		}
	case CARRAY_LONG:{
			long *longs = (long *) carr->data;
			lua_pushinteger(L, longs[index]);
			break;
		}
	case CARRAY_VOIDPTR:{
			void **ptrs = (void **) carr->data;
			lua_pushinteger(L, (lua_Integer) (uintptr_t) ptrs[index]);
			break;
		}
	}
	return 1;
}

/**
* Array assignment: carray[index] = value
*/
static int carray_newindex(lua_State *L)
{
	carray_t *carr = (carray_t *) luaL_checkudata(L, 1, CARRAY_META);
	lua_Integer index = luaL_checkinteger(L, 2);

	// Use 0-based indexing (C-style) - no conversion needed
	if (index < 0 || (size_t) index >= carr->length) {
		return luaL_error(L, "array index out of bounds");
	}

	switch (carr->type) {
	case CARRAY_CHARPTR:{
			char **strings = (char **) carr->data;
			// Free existing string
			if (strings[index]) {
				free(strings[index]);
				strings[index] = NULL;
			}
			// Set new string
			if (lua_isstring(L, 3)) {
				const char *str = lua_tostring(L, 3);
				strings[index] = strdup(str);
			} else if (lua_isinteger(L, 3)) {
				// Allow setting raw pointer
				strings[index] = (char *) (uintptr_t) lua_tointeger(L, 3);
			}
			break;
		}
	case CARRAY_INT:{
			int *ints = (int *) carr->data;
			ints[index] = (int) luaL_checkinteger(L, 3);
			break;
		}
	case CARRAY_LONG:{
			long *longs = (long *) carr->data;
			longs[index] = (long) luaL_checkinteger(L, 3);
			break;
		}
	case CARRAY_VOIDPTR:{
			void **ptrs = (void **) carr->data;
			ptrs[index] = (void *) (uintptr_t) luaL_checkinteger(L, 3);
			break;
		}
	}
	return 0;
}

/**
* Get raw C pointer for FFI usage
*/
static int carray_ptr(lua_State *L)
{
	carray_t *carr = (carray_t *) luaL_checkudata(L, 1, CARRAY_META);
	lua_pushinteger(L, (lua_Integer) (uintptr_t) carr->data);
	return 1;
}

/**
* Standalone function to print/debug any carray
*/
static int print_array(lua_State *L)
{
	// Check if argument is a carray userdata
	carray_t *carr = (carray_t *) luaL_testudata(L, 1, CARRAY_META);
	if (!carr) {
		return luaL_argerror(L, 1, "expected carray (created with lua2c)");
	}
	// Determine type name for display
	const char *type_name;
	switch (carr->type) {
	case CARRAY_CHARPTR:
		type_name = "char*";
		break;
	case CARRAY_INT:
		type_name = "int";
		break;
	case CARRAY_LONG:
		type_name = "long";
		break;
	case CARRAY_VOIDPTR:
		type_name = "void*";
		break;
	default:
		type_name = "unknown";
		break;
	}

	printf("Array (%s[%zu]) at %p:\n", type_name, carr->length, carr->data);

	for (size_t i = 0; i < carr->length; i++) {
		printf("  [%zu] = ", i);

		switch (carr->type) {
		case CARRAY_CHARPTR:{
				char **strings = (char **) carr->data;
				if (strings[i]) {
					if ((uintptr_t) strings[i] < 0x10000) {
						// Looks like a small number, probably a raw pointer value
						printf("(ptr) %p", (void *) strings[i]);
					} else {
						// Check if it's a readable string
						printf("\"%s\" (at %p)", strings[i], (void *) strings[i]);
					}
				} else {
					printf("NULL");
				}
				break;
			}
		case CARRAY_INT:{
				int *ints = (int *) carr->data;
				printf("%d", ints[i]);
				break;
			}
		case CARRAY_LONG:{
				long *longs = (long *) carr->data;
				printf("%ld", longs[i]);
				break;
			}
		case CARRAY_VOIDPTR:{
				void **ptrs = (void **) carr->data;
				printf("%p", ptrs[i]);
				break;
			}
		}
		printf("\n");
	}

	return 0;
}

/**
* Get array length
*/
static int carray_len(lua_State *L)
{
	carray_t *carr = (carray_t *) luaL_checkudata(L, 1, CARRAY_META);
	lua_pushinteger(L, carr->length);
	return 1;
}

/**
* Main conversion function: lua2c(table, type)
*/
static int lua2c(lua_State *L)
{
	// Check arguments
	luaL_checktype(L, 1, LUA_TTABLE);
	const char *type_str = luaL_checkstring(L, 2);

	// Determine target type
	carray_type_t type;
	size_t element_size;

	if (strcmp(type_str, "char*") == 0) {
		type = CARRAY_CHARPTR;
		element_size = sizeof(char *);
	} else if (strcmp(type_str, "int") == 0) {
		type = CARRAY_INT;
		element_size = sizeof(int);
	} else if (strcmp(type_str, "long") == 0) {
		type = CARRAY_LONG;
		element_size = sizeof(long);
	} else if (strcmp(type_str, "void*") == 0) {
		type = CARRAY_VOIDPTR;
		element_size = sizeof(void *);
	} else {
		return luaL_error(L, "unsupported type: %s", type_str);
	}

	// Get table length
	size_t length = lua_rawlen(L, 1);
	if (length == 0) {
		return luaL_error(L, "empty table");
	}
	// Create userdata
	carray_t *carr = (carray_t *) lua_newuserdata(L, sizeof(carray_t));
	carr->data = calloc(length, element_size);
	carr->length = length;
	carr->type = type;

	if (!carr->data) {
		return luaL_error(L, "memory allocation failed");
	}
	// Convert elements based on type
	for (size_t i = 0; i < length; i++) {
		lua_rawgeti(L, 1, i + 1);	// Lua arrays are 1-indexed

		switch (type) {
		case CARRAY_CHARPTR:{
				char **strings = (char **) carr->data;
				if (lua_isstring(L, -1)) {
					const char *str = lua_tostring(L, -1);
					strings[i] = strdup(str);
				} else if (lua_isinteger(L, -1)) {
					// Allow raw pointer addresses
					strings[i] = (char *) (uintptr_t) lua_tointeger(L, -1);
				} else {
					strings[i] = NULL;
				}
				break;
			}
		case CARRAY_INT:{
				int *ints = (int *) carr->data;
				ints[i] = (int) luaL_checkinteger(L, -1);
				break;
			}
		case CARRAY_LONG:{
				long *longs = (long *) carr->data;
				longs[i] = (long) luaL_checkinteger(L, -1);
				break;
			}
		case CARRAY_VOIDPTR:{
				void **ptrs = (void **) carr->data;
				ptrs[i] = (void *) (uintptr_t) luaL_checkinteger(L, -1);
				break;
			}
		}
		lua_pop(L, 1);	// Remove value from stack
	}

	// Set metatable
	if (luaL_getmetatable(L, CARRAY_META) == LUA_TNIL) {
		return luaL_error(L, "carray metatable not found - call create_carray_metatable() first");
	}
	lua_setmetatable(L, -2);

	return 1;
}

/**
* Create metatable for carray objects
*/
static void create_carray_metatable(lua_State *L)
{
	static const struct luaL_Reg carray_meta[] = {
		{ "__gc", carray_gc },
		{ "__index", carray_index },
		{ "__newindex", carray_newindex },
		{ "__len", carray_len },
		{ NULL, NULL }
	};

	luaL_newmetatable(L, CARRAY_META);
	luaL_setfuncs(L, carray_meta, 0);
	lua_pop(L, 1);
}

/**
* Initialize lua2c functionality 
*/
void init_lua2c(lua_State *L)
{
	create_carray_metatable(L);
	lua_pushcfunction(L, print_array);
	lua_setglobal(L, "print_array");
}



/**
* struct2c() - JSON-defined C structures for wsh
* Extends lua2c() with complex structure support
*/


/**
* GC for struct definitions
*/
static int struct_def_gc(lua_State *L)
{
	struct_def_t **def_ptr = (struct_def_t **) lua_touserdata(L, 1);
	if (def_ptr && *def_ptr) {
		free((*def_ptr)->fields);
		free(*def_ptr);
		*def_ptr = NULL;
	}
	return 0;
}

/**
* Garbage collection for structures
*/
static int cstruct_gc(lua_State *L)
{
	cstruct_t *cstruct = (cstruct_t *) luaL_checkudata(L, 1, CSTRUCT_META);
	if (cstruct->is_owned && cstruct->data) {
		// Free any allocated strings first
		struct_def_t *def = cstruct->definition;
		for (size_t i = 0; i < def->field_count; i++) {
			struct_field_t *field = &def->fields[i];
			if (strcmp(field->type, "char*") == 0) {
				void *field_ptr = (char *) cstruct->data + field->offset;
				char *str = *(char **) field_ptr;
				// Free string if it looks like we allocated it (not a low address)
				if (str && (uintptr_t) str > 0x10000) {
					free(str);
				}
			}
		}

		// Free the structure itself
		free(cstruct->data);
		cstruct->data = NULL;
	}
	// Note: struct_def_t is owned by separate userdata with its own GC
	return 0;
}

/**
* Get raw C pointer
*/
static int cstruct_ptr(lua_State *L)
{
	cstruct_t *cstruct = (cstruct_t *) luaL_checkudata(L, 1, CSTRUCT_META);
	lua_pushinteger(L, (lua_Integer) (uintptr_t) cstruct->data);
	return 1;
}

/**
* Field access: struct.field_name
*/
static int cstruct_index(lua_State *L)
{
	cstruct_t *cstruct = (cstruct_t *) luaL_checkudata(L, 1, CSTRUCT_META);
	const char *field_name = luaL_checkstring(L, 2);

	// Check for methods first
	if (strcmp(field_name, "ptr") == 0) {
		lua_pushcfunction(L, cstruct_ptr);
		return 1;
	}
	// Look for field by name
	struct_def_t *def = cstruct->definition;
	for (size_t i = 0; i < def->field_count; i++) {
		if (strcmp(def->fields[i].name, field_name) == 0) {
			struct_field_t *field = &def->fields[i];
			void *field_ptr = (char *) cstruct->data + field->offset;

			// Convert C value to Lua based on type
			if (strcmp(field->type, "int") == 0) {
				lua_pushinteger(L, *(int *) field_ptr);
			} else if (strcmp(field->type, "unsigned int") == 0) {
				lua_pushinteger(L, *(unsigned int *) field_ptr);
			} else if (strcmp(field->type, "long") == 0) {
				lua_pushinteger(L, *(long *) field_ptr);
			} else if (strcmp(field->type, "unsigned long") == 0) {
				lua_pushinteger(L, *(unsigned long *) field_ptr);
			} else if (strcmp(field->type, "unsigned short") == 0) {
				lua_pushinteger(L, *(unsigned short *) field_ptr);
			} else if (strcmp(field->type, "unsigned char") == 0) {
				lua_pushinteger(L, *(unsigned char *) field_ptr);
			} else if (strcmp(field->type, "char*") == 0) {
				char *str = *(char **) field_ptr;
				if (str) {
					lua_pushstring(L, str);
				} else {
					lua_pushnil(L);
				}
			} else if (strcmp(field->type, "void*") == 0) {
				lua_pushinteger(L, (lua_Integer) (uintptr_t) (*(void **) field_ptr));
			} else if (strstr(field->type, "[") != NULL) {
				// Handle arrays - return as hex string for now
				char hex_str[256] = { 0 };
				snprintf(hex_str, sizeof(hex_str), "Array@%p[%zu]", field_ptr, field->size);
				lua_pushstring(L, hex_str);
			} else {
				// Unknown type, return as raw pointer
				lua_pushinteger(L, (lua_Integer) (uintptr_t) field_ptr);
			}
			return 1;
		}
	}

	// Field not found
	lua_pushnil(L);
	return 1;
}

/**
* Field assignment: struct.field_name = value
*/
static int cstruct_newindex(lua_State *L)
{
	cstruct_t *cstruct = (cstruct_t *) luaL_checkudata(L, 1, CSTRUCT_META);
	const char *field_name = luaL_checkstring(L, 2);

	// Look for field by name
	struct_def_t *def = cstruct->definition;
	for (size_t i = 0; i < def->field_count; i++) {
		if (strcmp(def->fields[i].name, field_name) == 0) {
			struct_field_t *field = &def->fields[i];
			void *field_ptr = (char *) cstruct->data + field->offset;

			// Set C value from Lua based on type
			if (strcmp(field->type, "int") == 0) {
				*(int *) field_ptr = (int) luaL_checkinteger(L, 3);
			} else if (strcmp(field->type, "unsigned int") == 0) {
				*(unsigned int *) field_ptr = (unsigned int) luaL_checkinteger(L, 3);
			} else if (strcmp(field->type, "long") == 0) {
				*(long *) field_ptr = (long) luaL_checkinteger(L, 3);
			} else if (strcmp(field->type, "char*") == 0) {
				char **str_ptr = (char **) field_ptr;
				// Free existing string if it looks like we allocated it
				if (*str_ptr && (uintptr_t) * str_ptr > 0x10000) {
					free(*str_ptr);
				}
				// Set new string
				if (lua_isstring(L, 3)) {
					const char *str = lua_tostring(L, 3);
					*str_ptr = strdup(str);
				} else if (lua_isinteger(L, 3)) {
					*str_ptr = (char *) (uintptr_t) lua_tointeger(L, 3);
				} else {
					*str_ptr = NULL;
				}
			} else if (strcmp(field->type, "void*") == 0) {
				*(void **) field_ptr = (void *) (uintptr_t) luaL_checkinteger(L, 3);
			}
			return 0;
		}
	}

	return luaL_error(L, "unknown field '%s' in structure", field_name);
}

/**
* Debug function to print structure contents
*/
static int print_struct(lua_State *L)
{
	cstruct_t *cstruct = (cstruct_t *) luaL_testudata(L, 1, CSTRUCT_META);
	if (!cstruct) {
		return luaL_argerror(L, 1, "expected cstruct (created with struct2c)");
	}

	struct_def_t *def = cstruct->definition;
	printf("Struct %s (%zu bytes) at %p:\n", def->name, def->total_size, cstruct->data);

	for (size_t i = 0; i < def->field_count; i++) {
		struct_field_t *field = &def->fields[i];
		void *field_ptr = (char *) cstruct->data + field->offset;

		printf("  .%s (@%zu, %s) = ", field->name, field->offset, field->type);

		if (strcmp(field->type, "int") == 0) {
			printf("%d", *(int *) field_ptr);
		} else if (strcmp(field->type, "unsigned int") == 0) {
			printf("%u", *(unsigned int *) field_ptr);
		} else if (strcmp(field->type, "long") == 0) {
			printf("%ld", *(long *) field_ptr);
		} else if (strcmp(field->type, "unsigned long") == 0) {
			printf("0x%lx", *(unsigned long *) field_ptr);
		} else if (strcmp(field->type, "unsigned short") == 0) {
			printf("%u", *(unsigned short *) field_ptr);
		} else if (strcmp(field->type, "unsigned char") == 0) {
			printf("%u", *(unsigned char *) field_ptr);
		} else if (strcmp(field->type, "char*") == 0) {
			char *str = *(char **) field_ptr;
			if (str) {
				printf("\"%s\" (at %p)", str, (void *) str);
			} else {
				printf("NULL");
			}
		} else if (strcmp(field->type, "void*") == 0) {
			printf("%p", *(void **) field_ptr);
		} else if (strstr(field->type, "[") != NULL) {
			// Handle arrays - show first few bytes as hex
			printf("[ ");
			unsigned char *bytes = (unsigned char *) field_ptr;
			size_t show_bytes = (field->size > 16) ? 16 : field->size;
			for (size_t j = 0; j < show_bytes; j++) {
				printf("%02x ", bytes[j]);
			}
			if (field->size > 16)
				printf("... ");
			printf("]");
		} else {
			printf("<%s at %p>", field->type, field_ptr);
		}
		printf("\n");
	}

	return 0;
}

/**
* Load JSON structure definition: load_struct_def("filename.json")
*/
static int load_struct_def(lua_State *L)
{
	const char *filename = luaL_checkstring(L, 1);

	// Read JSON file
	FILE *f = fopen(filename, "r");
	if (!f) {
		return luaL_error(L, "cannot open file '%s'", filename);
	}
	// Get file size
	fseek(f, 0, SEEK_END);
	long fsize = ftell(f);
	fseek(f, 0, SEEK_SET);

	// Read file contents
	char *json_str = malloc(fsize + 1);
	fread(json_str, fsize, 1, f);
	json_str[fsize] = '\0';
	fclose(f);

	// Parse JSON using Lua's json library
	lua_getglobal(L, "json");
	if (lua_isnil(L, -1)) {
		free(json_str);
		return luaL_error(L, "json library not loaded - require('json') first");
	}

	lua_getfield(L, -1, "decode");
	lua_pushstring(L, json_str);
	lua_call(L, 1, 1);	// Call json.decode(json_str)
	free(json_str);
	lua_remove(L, -2);	// Remove json module from stack

	// Now we have the parsed JSON table on stack
	// Convert to struct_def_t
	struct_def_t *def = malloc(sizeof(struct_def_t));
	memset(def, 0, sizeof(struct_def_t));

	// Extract structure name
	lua_getfield(L, -1, "name");
	if (lua_isstring(L, -1)) {
		strncpy(def->name, lua_tostring(L, -1), sizeof(def->name) - 1);
	}
	lua_pop(L, 1);

	// Extract size
	lua_getfield(L, -1, "size");
	if (lua_isinteger(L, -1)) {
		def->total_size = (size_t) lua_tointeger(L, -1);
	}
	lua_pop(L, 1);

	// Extract alignment (optional, default to 8)
	lua_getfield(L, -1, "alignment");
	if (lua_isinteger(L, -1)) {
		def->alignment = (size_t) lua_tointeger(L, -1);
	} else {
		def->alignment = 8;	// Default alignment
	}
	lua_pop(L, 1);

	// Extract fields array
	lua_getfield(L, -1, "fields");
	if (!lua_istable(L, -1)) {
		free(def);
		return luaL_error(L, "structure definition missing 'fields' array");
	}
	// Get number of fields
	def->field_count = lua_rawlen(L, -1);
	if (def->field_count == 0) {
		free(def);
		lua_pop(L, 2);
		return luaL_error(L, "structure has no fields");
	}
	// Allocate fields array
	def->fields = malloc(def->field_count * sizeof(struct_field_t));

	// Parse each field
	for (size_t i = 0; i < def->field_count; i++) {
		lua_rawgeti(L, -1, i + 1);	// Get field[i]

		if (!lua_istable(L, -1)) {
			free(def->fields);
			free(def);
			return luaL_error(L, "field %zu is not a table", i);
		}

		struct_field_t *field = &def->fields[i];
		memset(field, 0, sizeof(struct_field_t));

		// Field name
		lua_getfield(L, -1, "name");
		if (lua_isstring(L, -1)) {
			strncpy(field->name, lua_tostring(L, -1), sizeof(field->name) - 1);
		}
		lua_pop(L, 1);

		// Field type
		lua_getfield(L, -1, "type");
		if (lua_isstring(L, -1)) {
			strncpy(field->type, lua_tostring(L, -1), sizeof(field->type) - 1);
		}
		lua_pop(L, 1);

		// Field offset
		lua_getfield(L, -1, "offset");
		if (lua_isinteger(L, -1)) {
			field->offset = (size_t) lua_tointeger(L, -1);
		}
		lua_pop(L, 1);

		// Field size
		lua_getfield(L, -1, "size");
		if (lua_isinteger(L, -1)) {
			field->size = (size_t) lua_tointeger(L, -1);
		}
		lua_pop(L, 1);

		lua_pop(L, 1);	// Remove field table
	}

	lua_pop(L, 2);		// Remove fields array and main table

	// Store definition in userdata with proper metatable
	struct_def_t **def_ptr = (struct_def_t **) lua_newuserdata(L, sizeof(struct_def_t *));
	*def_ptr = def;

	// Set the proper metatable
	luaL_getmetatable(L, STRUCT_DEF_META);
	lua_setmetatable(L, -2);

	return 1;		// Return userdata containing struct definition
}

/**
* Create metatable for structure objects
*/
static void create_cstruct_metatable(lua_State *L)
{
	static const struct luaL_Reg cstruct_meta[] = {
		{ "__gc", cstruct_gc },
		{ "__index", cstruct_index },
		{ "__newindex", cstruct_newindex },
		{ NULL, NULL }
	};

	luaL_newmetatable(L, CSTRUCT_META);
	luaL_setfuncs(L, cstruct_meta, 0);
	lua_pop(L, 1);
}

/**
* Create metatable for structure definitions
*/
static void create_struct_def_metatable(lua_State *L)
{
	static const struct luaL_Reg struct_def_meta[] = {
		{ "__gc", struct_def_gc },
		{ NULL, NULL }
	};

	luaL_newmetatable(L, STRUCT_DEF_META);
	luaL_setfuncs(L, struct_def_meta, 0);
	lua_pop(L, 1);
}

/**
* Main structure creation function: struct2c(data, struct_def)
*/
static int struct2c(lua_State *L)
{
	// Arg 1: Lua table with field data
	luaL_checktype(L, 1, LUA_TTABLE);

	// Arg 2: Structure definition (userdata from load_struct_def)
	struct_def_t **def_ptr = (struct_def_t **) luaL_checkudata(L, 2, STRUCT_DEF_META);
	if (!def_ptr || !*def_ptr) {
		return luaL_error(L, "invalid structure definition");
	}

	struct_def_t *def = *def_ptr;

	// Allocate memory for the C structure
	void *struct_data = calloc(1, def->total_size);
	if (!struct_data) {
		return luaL_error(L, "memory allocation failed for structure");
	}
	// Populate fields from Lua table
	for (size_t i = 0; i < def->field_count; i++) {
		struct_field_t *field = &def->fields[i];
		void *field_ptr = (char *) struct_data + field->offset;

		// Skip padding fields (names starting with _pad)
		if (strncmp(field->name, "_pad", 4) == 0) {
			continue;
		}
		// Get field value from Lua table
		lua_getfield(L, 1, field->name);

		if (lua_isnil(L, -1)) {
			// Field not provided, leave as zero (calloc initialized)
			lua_pop(L, 1);
			continue;
		}
		// Set field value based on type
		if (strcmp(field->type, "int") == 0) {
			if (lua_isinteger(L, -1)) {
				*(int *) field_ptr = (int) lua_tointeger(L, -1);
			}
		} else if (strcmp(field->type, "unsigned int") == 0) {
			if (lua_isinteger(L, -1)) {
				*(unsigned int *) field_ptr = (unsigned int) lua_tointeger(L, -1);
			}
		} else if (strcmp(field->type, "long") == 0) {
			if (lua_isinteger(L, -1)) {
				*(long *) field_ptr = (long) lua_tointeger(L, -1);
			}
		} else if (strcmp(field->type, "unsigned long") == 0) {
			if (lua_isinteger(L, -1)) {
				*(unsigned long *) field_ptr = (unsigned long) lua_tointeger(L, -1);
			}
		} else if (strcmp(field->type, "unsigned short") == 0) {
			if (lua_isinteger(L, -1)) {
				*(unsigned short *) field_ptr = (unsigned short) lua_tointeger(L, -1);
			}
		} else if (strcmp(field->type, "unsigned char") == 0) {
			if (lua_isinteger(L, -1)) {
				*(unsigned char *) field_ptr = (unsigned char) lua_tointeger(L, -1);
			}
		} else if (strcmp(field->type, "char*") == 0) {
			if (lua_isstring(L, -1)) {
				const char *str = lua_tostring(L, -1);
				*(char **) field_ptr = strdup(str);
			} else if (lua_isinteger(L, -1)) {
				// Allow raw pointer values
				*(char **) field_ptr = (char *) (uintptr_t) lua_tointeger(L, -1);
			}
		} else if (strcmp(field->type, "void*") == 0) {
			if (lua_isinteger(L, -1)) {
				*(void **) field_ptr = (void *) (uintptr_t) lua_tointeger(L, -1);
			}
		} else if (strstr(field->type, "[") != NULL) {
			// Handle arrays - skip for now in struct2c (would need special handling)
			printf("Warning: array field '%s' of type '%s' skipped in struct2c\n", field->name, field->type);
		} else {
			// Unknown type - skip with warning
			printf("Warning: unknown field type '%s' for field '%s'\n", field->type, field->name);
		}

		lua_pop(L, 1);	// Remove field value
	}

	// Create cstruct userdata
	cstruct_t *cstruct = (cstruct_t *) lua_newuserdata(L, sizeof(cstruct_t));
	cstruct->data = struct_data;
	cstruct->definition = def;
	cstruct->is_owned = 1;	// We own this memory

	// Set metatable
	luaL_getmetatable(L, CSTRUCT_META);
	lua_setmetatable(L, -2);

	return 1;		// Return cstruct userdata
}

/**
* Overlay structure definition onto existing memory: ptr2struct(memory_ptr, size, struct_def)
*/
static int ptr2struct(lua_State *L)
{
	// Arg 1: Memory pointer (integer address)
	lua_Integer ptr_addr = luaL_checkinteger(L, 1);
	void *memory_ptr = (void *) (uintptr_t) ptr_addr;

	// Arg 2: Size of memory region (for bounds checking)
	size_t memory_size = (size_t) luaL_checkinteger(L, 2);

	// Arg 3: Structure definition
	struct_def_t **def_ptr = (struct_def_t **) luaL_checkudata(L, 3, STRUCT_DEF_META);
	if (!def_ptr || !*def_ptr) {
		return luaL_error(L, "invalid structure definition");
	}

	struct_def_t *def = *def_ptr;

	// Validate memory region size
	if (memory_size < def->total_size) {
		return luaL_error(L, "memory region too small: need %zu bytes, got %zu", def->total_size, memory_size);
	}
	// Create cstruct that points to existing memory (not owned)
	cstruct_t *cstruct = (cstruct_t *) lua_newuserdata(L, sizeof(cstruct_t));
	cstruct->data = memory_ptr;
	cstruct->definition = def;
	cstruct->is_owned = 0;	// We don't own this memory - don't free it!

	// Set metatable
	luaL_getmetatable(L, CSTRUCT_META);
	lua_setmetatable(L, -2);

	return 1;		// Return cstruct userdata (overlay view)
}

/**
* Copy memory data into new managed structure: memory2c(memory_ptr, struct_def)
*/
static int memory2c(lua_State *L)
{
	// Arg 1: Memory pointer (integer address)
	lua_Integer ptr_addr = luaL_checkinteger(L, 1);
	void *memory_ptr = (void *) (uintptr_t) ptr_addr;

	// Arg 2: Structure definition
	struct_def_t **def_ptr = (struct_def_t **) luaL_checkudata(L, 2, STRUCT_DEF_META);
	if (!def_ptr || !*def_ptr) {
		return luaL_error(L, "invalid structure definition");
	}

	struct_def_t *def = *def_ptr;

	// Allocate new memory for the structure
	void *struct_data = malloc(def->total_size);
	if (!struct_data) {
		return luaL_error(L, "memory allocation failed for structure");
	}
	// Copy raw memory data
	memcpy(struct_data, memory_ptr, def->total_size);

	// For string fields, we need to copy the pointed-to strings too
	for (size_t i = 0; i < def->field_count; i++) {
		struct_field_t *field = &def->fields[i];
		if (strcmp(field->type, "char*") == 0) {
			void *field_ptr = (char *) struct_data + field->offset;
			char *original_str = *(char **) field_ptr;
			if (original_str && (uintptr_t) original_str > 0x10000) {
				// Copy the string to our own memory
				*(char **) field_ptr = strdup(original_str);
			}
		}
	}

	// Create cstruct that owns the copied memory
	cstruct_t *cstruct = (cstruct_t *) lua_newuserdata(L, sizeof(cstruct_t));
	cstruct->data = struct_data;
	cstruct->definition = def;
	cstruct->is_owned = 1;	// We own this memory

	// Set metatable
	luaL_getmetatable(L, CSTRUCT_META);
	lua_setmetatable(L, -2);

	return 1;		// Return cstruct userdata (independent copy)
}

/**
* Initialize struct2c functionality
*/
void init_struct2c(lua_State *L)
{
	create_cstruct_metatable(L);
	create_struct_def_metatable(L);
}

/**
* kcontext() -> table
*
* Dump the userland-visible projection of this task's kernel context -- c2 in
* the context-layer model. The backing task_struct lives in ring 0 and cannot
* be read directly from here; what this returns is the state the kernel
* *exports* of it, through two channels:
*
*   Tier 1 -- direct syscalls (always available, even with no /proc):
*             identity (pid/tid/ppid), credentials (uid/gid + capabilities),
*             cwd, blocked signal mask, resource limits.
*   Tier 2 -- /proc/self/ (richer, optional): umask, per-fd target + file
*             offset + flags, signal dispositions (caught/ignored/pending),
*             namespaces.
*
* The two channels do NOT cover the same fields: umask, per-fd offsets, signal
* dispositions and namespace identities have no syscall mirror, so when /proc
* is absent (minimal container, chroot, hidepid) that subset of c2 becomes
* unobservable from userland. The returned table carries a boolean "proc" so
* the caller knows which projection it got.
*
* This is c2 observed as *content* -- contrast c3 (hardware: caches, MSRs),
* which the kernel exposes only as effect/counts, never as a struct to read.
*/
static int kcontext(lua_State * L)
{
	char buf[512];
	int have_proc;

	lua_newtable(L);

	/* One cheap probe decides whether the richer /proc tier runs. */
	have_proc = (access("/proc/self/status", R_OK) == 0);
	lua_pushstring(L, "proc");
	lua_pushboolean(L, have_proc);
	lua_settable(L, -3);

	/* ================= TIER 1 : syscalls (no /proc needed) ================= */

	/* --- identity (task_struct pid / tgid / real_parent) --- */
	lua_pushstring(L, "pid");  lua_pushinteger(L, getpid());                   lua_settable(L, -3);
	lua_pushstring(L, "tid");
#ifdef __linux__
	lua_pushinteger(L, (lua_Integer)syscall(SYS_gettid));
#else
	lua_pushinteger(L, (lua_Integer)getpid()); /* no portable gettid; main-thread tid==pid here */
#endif
	lua_settable(L, -3);
	lua_pushstring(L, "ppid"); lua_pushinteger(L, getppid());                  lua_settable(L, -3);
	lua_pushstring(L, "pgrp"); lua_pushinteger(L, getpgrp());                  lua_settable(L, -3);
	lua_pushstring(L, "sid");  lua_pushinteger(L, getsid(0));                  lua_settable(L, -3);

	/* --- credentials: ids (struct cred) --- */
	lua_pushstring(L, "uid");  lua_pushinteger(L, getuid());  lua_settable(L, -3);
	lua_pushstring(L, "euid"); lua_pushinteger(L, geteuid()); lua_settable(L, -3);
	lua_pushstring(L, "gid");  lua_pushinteger(L, getgid());  lua_settable(L, -3);
	lua_pushstring(L, "egid"); lua_pushinteger(L, getegid()); lua_settable(L, -3);

#ifdef __linux__
	/* --- credentials: capability sets (struct cred -> cap_*) ---
	 * Read via capget() so caps are in the always-available tier rather than
	 * parsed from /proc. CapEff is the behaviour-deciding one: whether a
	 * privileged operation in the called function succeeds or returns EPERM.
	 * capget() with the v3 header returns two 32-bit words per set (low/high);
	 * we fold each set into a 64-bit value. */
	{
		struct __user_cap_header_struct hdr;
		struct __user_cap_data_struct   data[2];	/* _LINUX_CAPABILITY_U32S_3 == 2 */

		memset(&hdr, 0, sizeof(hdr));
		memset(data, 0, sizeof(data));
		hdr.version = _LINUX_CAPABILITY_VERSION_3;
		hdr.pid = 0;	/* self */

		if (syscall(SYS_capget, &hdr, data) == 0) {
			unsigned long long eff = ((unsigned long long)data[1].effective   << 32) | data[0].effective;
			unsigned long long prm = ((unsigned long long)data[1].permitted   << 32) | data[0].permitted;
			unsigned long long inh = ((unsigned long long)data[1].inheritable << 32) | data[0].inheritable;

			lua_pushstring(L, "cap");
			lua_newtable(L);
			lua_pushstring(L, "eff"); lua_pushinteger(L, (lua_Integer)eff); lua_settable(L, -3);
			lua_pushstring(L, "prm"); lua_pushinteger(L, (lua_Integer)prm); lua_settable(L, -3);
			lua_pushstring(L, "inh"); lua_pushinteger(L, (lua_Integer)inh); lua_settable(L, -3);
			lua_settable(L, -3);
		}
	}
#endif /* __linux__ */

	/* --- fs_struct: cwd (getcwd is a syscall; no /proc) --- */
	if (getcwd(buf, sizeof(buf))) {
		lua_pushstring(L, "cwd"); lua_pushstring(L, buf); lua_settable(L, -3);
	}

	/* --- signal_struct: BLOCKED mask, via sigprocmask (syscall) --- */
#ifndef _NSIG
#  ifdef NSIG
#    define _NSIG NSIG
#  else
#    define _NSIG 64
#  endif
#endif
	{
		sigset_t set;
		if (sigprocmask(SIG_BLOCK, NULL, &set) == 0) {
			unsigned long long m = 0;
			int s;
			for (s = 0; s < 64 && s < _NSIG; s++)
				if (sigismember(&set, s + 1)) m |= (1ULL << s);
			lua_pushstring(L, "sigblk");
			lua_pushinteger(L, (lua_Integer) m);
			lua_settable(L, -3);
		}
	}

	/* --- signal_struct / rlimit: resource limits, via getrlimit (syscall).
	 * RLIMIT_STACK bounds recursion depth (ties to wsh's own stack-overflow
	 * detection); RLIMIT_NOFILE bounds how many fds the function can open.
	 * RLIM_INFINITY is reported as -1 so "unlimited" is unambiguous in Lua. */
	{
		static const struct { int r; const char *k; } rl[] = {
			{ RLIMIT_NOFILE, "nofile" },
			{ RLIMIT_STACK,  "stack"  },
#ifdef RLIMIT_AS
			{ RLIMIT_AS,     "as"     },
#endif
			{ RLIMIT_CORE,   "core"   },
			{ RLIMIT_CPU,    "cpu"    },
			{ -1, 0 }
		};
		int i;
		lua_pushstring(L, "rlimit");
		lua_newtable(L);
		for (i = 0; rl[i].k; i++) {
			struct rlimit lim;
			if (getrlimit(rl[i].r, &lim) == 0) {
				lua_pushstring(L, rl[i].k);
				lua_pushinteger(L, lim.rlim_cur == RLIM_INFINITY
						? (lua_Integer)-1
						: (lua_Integer)lim.rlim_cur);
				lua_settable(L, -3);
			}
		}
		lua_settable(L, -3);
	}

	/* ================= TIER 2 : /proc/self/ (optional) ================= */
	if (!have_proc) {
		/* Syscall-only projection. Caller already saw proc=false; the
		 * /proc-exclusive fields (umask, fd offsets, sig dispositions,
		 * namespaces) are simply absent -- that part of c2 is dark here. */
		return 1;
	}

	/* --- /proc/self/status: umask, signal dispositions ---
	 * umask is read from status (the "Umask:" line) rather than via the
	 * umask() syscall ON PURPOSE: umask(m) has no read-only form -- it SETS
	 * and returns the previous value, so reading it via the syscall would
	 * perturb the very state we claim to observe. The /proc export exists
	 * precisely to make it observable without the set side effect.
	 * SigIgn/SigCgt/SigPnd are the dispositions: which signals are ignored,
	 * caught, or pending -- relevant because the function under test (and
	 * wsh's own fault oracle) install handlers. */
	{
		FILE *f = fopen("/proc/self/status", "r");
		if (f) {
			char line[256];
			while (fgets(line, sizeof(line), f)) {
				unsigned int um;
				unsigned long long v;
				if (sscanf(line, "Umask:\t%o", &um) == 1) {
					lua_pushstring(L, "umask");
					lua_pushinteger(L, (lua_Integer) um);
					lua_settable(L, -3);
				} else if (sscanf(line, "SigIgn:\t%llx", &v) == 1) {
					lua_pushstring(L, "sigign");
					lua_pushinteger(L, (lua_Integer) v);
					lua_settable(L, -3);
				} else if (sscanf(line, "SigCgt:\t%llx", &v) == 1) {
					lua_pushstring(L, "sigcgt");
					lua_pushinteger(L, (lua_Integer) v);
					lua_settable(L, -3);
				} else if (sscanf(line, "SigPnd:\t%llx", &v) == 1) {
					lua_pushstring(L, "sigpnd");
					lua_pushinteger(L, (lua_Integer) v);
					lua_settable(L, -3);
				}
			}
			fclose(f);
		}
	}

	/* --- fs_struct: chroot root, via /proc/self/root symlink --- */
	{
		ssize_t rn = readlink("/proc/self/root", buf, sizeof(buf) - 1);
		if (rn > 0) {
			buf[rn] = 0;
			lua_pushstring(L, "root");
			lua_pushstring(L, buf);
			lua_settable(L, -3);
		}
	}

	/* --- files_struct -> struct file: per-fd target, OFFSET, flags ---
	 * The offset (f_pos) is live kernel state the function under test depends
	 * on but never receives as a parameter: the same read(fd,...) returns
	 * different bytes at a different pos. This is the headline c2 specimen --
	 * ambient, mutable, per-open-file, with no syscall mirror, exported only
	 * via /proc/self/fdinfo/N and /proc/self/fd/N.
	 * NB: f_pos belongs to the open-file-description, so dup()ed / inherited
	 * fds share one offset -- pos is a property of the OFD, not strictly the fd.
	 * NB: /proc/self/fdinfo prints "flags:" in OCTAL. */
	{
		DIR *d = opendir("/proc/self/fd");
		lua_pushstring(L, "fds");
		lua_newtable(L);			/* fds = { [fd] = { path, pos, flags, mnt_id } } */
		if (d) {
			struct dirent *e;
			while ((e = readdir(d))) {
				int fd;
				char lpath[64], fdipath[64], target[256];
				ssize_t tn;
				FILE *fi;

				if (e->d_name[0] == '.') { continue; }
				fd = atoi(e->d_name);

				lua_pushinteger(L, fd);
				lua_newtable(L);	/* one record */

				/* what it points at */
				snprintf(lpath, sizeof(lpath), "/proc/self/fd/%d", fd);
				tn = readlink(lpath, target, sizeof(target) - 1);
				if (tn > 0) {
					target[tn] = 0;
					lua_pushstring(L, "path");
					lua_pushstring(L, target);
					lua_settable(L, -3);
				}

				/* offset + flags + mnt_id */
				snprintf(fdipath, sizeof(fdipath), "/proc/self/fdinfo/%d", fd);
				fi = fopen(fdipath, "r");
				if (fi) {
					char line[128];
					while (fgets(line, sizeof(line), fi)) {
						unsigned long long v;
						if (sscanf(line, "pos:\t%llu", &v) == 1) {
							lua_pushstring(L, "pos");
							lua_pushinteger(L, (lua_Integer) v);
							lua_settable(L, -3);
						} else if (sscanf(line, "flags:\t%llo", &v) == 1) {
							/* flags printed in octal by the kernel */
							lua_pushstring(L, "flags");
							lua_pushinteger(L, (lua_Integer) v);
							lua_settable(L, -3);
						} else if (sscanf(line, "mnt_id:\t%llu", &v) == 1) {
							lua_pushstring(L, "mnt_id");
							lua_pushinteger(L, (lua_Integer) v);
							lua_settable(L, -3);
						}
					}
					fclose(fi);
				}

				lua_settable(L, -3);	/* fds[fd] = record */
			}
			closedir(d);
		}
		lua_settable(L, -3);		/* ctx.fds = fds */
	}

	/* --- nsproxy: namespace identities, via /proc/self/ns/ symlinks.
	 * Each symlink target is like "net:[4026531840]"; the inode in brackets
	 * identifies the namespace. net ns changes what connect() reaches (ties
	 * to c4); mnt ns changes what paths resolve to. --- */
	{
		static const char *ns[] = {
			"pid", "net", "mnt", "uts", "ipc", "user", "cgroup", "time", 0
		};
		int i;
		lua_pushstring(L, "ns");
		lua_newtable(L);
		for (i = 0; ns[i]; i++) {
			char path[64];
			ssize_t nn;
			snprintf(path, sizeof(path), "/proc/self/ns/%s", ns[i]);
			nn = readlink(path, buf, sizeof(buf) - 1);
			if (nn > 0) {
				buf[nn] = 0;
				lua_pushstring(L, ns[i]);
				lua_pushstring(L, buf);
				lua_settable(L, -3);
			}
		}
		lua_settable(L, -3);
	}

	return 1;	/* the table */
}
