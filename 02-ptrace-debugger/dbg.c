#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/personality.h>
#include <sys/ptrace.h>
#include <sys/types.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct breakpoint {
	unsigned long addr;
	long saved_word;
	bool set;
	bool enabled;
	bool sticky;
} breakpoint_t;

static unsigned long program_base;

static void die(const char *msg)
{
	perror(msg);
	exit(EXIT_FAILURE);
}

static void ptrace_check(long result, const char *op)
{
	if (result == -1) {
		die(op);
	}
}

static long read_word(pid_t pid, unsigned long addr)
{
	errno = 0;
	/* Read one machine word from the traced process memory. */
	long word = ptrace(PTRACE_PEEKTEXT, pid, (void *)addr, NULL);
	if (word == -1 && errno != 0) {
		die("ptrace(PTRACE_PEEKTEXT)");
	}
	return word;
}

static void write_word(pid_t pid, unsigned long addr, long word)
{
	/* Write one machine word to the traced process memory. */
	long result = ptrace(PTRACE_POKETEXT, pid, (void *)addr, (void *)word);
	ptrace_check(result, "ptrace(PTRACE_POKETEXT)");
}

static unsigned long normalize_addr(unsigned long addr)
{
	/* Objdump/nm show PIE offsets. Add the runtime base to get real address. */
	if (program_base != 0 && addr < program_base) {
		return program_base + addr;
	}
	return addr;
}

static bool parse_hex(const char *text, unsigned long *value)
{
	char *end = NULL;
	errno = 0;
	unsigned long parsed = strtoul(text, &end, 16);
	if (errno != 0 || end == text) {
		return false;
	}
	while (*end == ' ' || *end == '\t' || *end == '\n') {
		end++;
	}
	if (*end != '\0') {
		return false;
	}
	*value = parsed;
	return true;
}

static unsigned long read_program_base(pid_t pid)
{
	/* The first address in /proc/<pid>/maps is where the PIE program is loaded. */
	char path[64];
	snprintf(path, sizeof(path), "/proc/%d/maps", pid);

	FILE *maps = fopen(path, "r");
	if (maps == NULL) {
		die("fopen(/proc/<pid>/maps)");
	}

	char line[256];
	if (fgets(line, sizeof(line), maps) == NULL) {
		fclose(maps);
		die("fgets(/proc/<pid>/maps)");
	}
	fclose(maps);

	char *dash = strchr(line, '-');
	if (dash == NULL) {
		fprintf(stderr, "Invalid /proc/<pid>/maps format\n");
		exit(EXIT_FAILURE);
	}
	*dash = '\0';
	return strtoul(line, NULL, 16);
}

static void get_regs(pid_t pid, struct user_regs_struct *regs)
{
	/* Copy CPU registers from the child to this debugger. */
	long result = ptrace(PTRACE_GETREGS, pid, NULL, regs);
	ptrace_check(result, "ptrace(PTRACE_GETREGS)");
}

static void set_regs(pid_t pid, const struct user_regs_struct *regs)
{
	/* Copy modified CPU registers back to the child. */
	long result = ptrace(PTRACE_SETREGS, pid, NULL, regs);
	ptrace_check(result, "ptrace(PTRACE_SETREGS)");
}

static unsigned long current_eip(pid_t pid)
{
	struct user_regs_struct regs;
	get_regs(pid, &regs);
	return regs.eip;
}

static void enable_breakpoint(pid_t pid, breakpoint_t *bp)
{
	if (!bp->set || bp->enabled) {
		return;
	}

	/* Save original instruction byte and replace it with int3 (0xcc). */
	bp->saved_word = read_word(pid, bp->addr);
	long trap_word = (bp->saved_word & ~0xffL) | 0xcc;
	write_word(pid, bp->addr, trap_word);
	bp->enabled = true;
}

static void disable_breakpoint(pid_t pid, breakpoint_t *bp)
{
	if (!bp->set || !bp->enabled) {
		return;
	}

	/* Put the original instruction word back. */
	write_word(pid, bp->addr, bp->saved_word);
	bp->enabled = false;
}

static void clear_breakpoint(pid_t pid, breakpoint_t *bp)
{
	disable_breakpoint(pid, bp);
	memset(bp, 0, sizeof(*bp));
}

static void set_breakpoint(pid_t pid, breakpoint_t *bp, unsigned long addr, bool sticky)
{
	if (bp->set) {
		printf("Breakpoint already set at 0x%lx\n", bp->addr);
		return;
	}

	bp->addr = normalize_addr(addr);
	bp->set = true;
	bp->sticky = sticky;
	bp->enabled = false;
	enable_breakpoint(pid, bp);

	printf("Breakpoint set at 0x%lx\n", bp->addr);
}

static bool wait_for_child(pid_t pid, int *status)
{
	if (waitpid(pid, status, 0) == -1) {
		die("waitpid");
	}

	if (WIFEXITED(*status)) {
		printf("Child exited with status %d\n", WEXITSTATUS(*status));
		return false;
	}
	if (WIFSIGNALED(*status)) {
		printf("Child killed by signal %d\n", WTERMSIG(*status));
		return false;
	}
	return true;
}

static bool single_step(pid_t pid);

static bool handle_breakpoint_stop(pid_t pid, breakpoint_t *bp)
{
	if (!bp->set || !bp->enabled) {
		return true;
	}

	struct user_regs_struct regs;
	get_regs(pid, &regs);
	if ((unsigned long)regs.eip != bp->addr + 1) {
		return true;
	}

	/* int3 moves eip one byte forward, so move it back to the real instruction. */
	regs.eip = bp->addr;
	set_regs(pid, &regs);
	disable_breakpoint(pid, bp);

	printf("Breakpoint hit at 0x%lx\n", bp->addr);
	if (bp->sticky) {
		/* For bs: execute the original instruction now, then set int3 again. */
		if (!single_step(pid)) {
			return false;
		}
		enable_breakpoint(pid, bp);
	} else {
		memset(bp, 0, sizeof(*bp));
	}

	return true;
}

static bool continue_and_wait(pid_t pid, breakpoint_t *bp)
{
	/* Continue child execution until it exits or receives a signal. */
	long result = ptrace(PTRACE_CONT, pid, NULL, NULL);
	ptrace_check(result, "ptrace(PTRACE_CONT)");

	int status;
	if (!wait_for_child(pid, &status)) {
		return false;
	}
	if (WIFSTOPPED(status)) {
		if (!handle_breakpoint_stop(pid, bp)) {
			return false;
		}
		printf("Child stopped by signal %d at 0x%lx\n", WSTOPSIG(status), current_eip(pid));
	}
	return true;
}

static bool single_step(pid_t pid)
{
	/* Execute exactly one child instruction. */
	long result = ptrace(PTRACE_SINGLESTEP, pid, NULL, NULL);
	ptrace_check(result, "ptrace(PTRACE_SINGLESTEP)");

	int status;
	return wait_for_child(pid, &status);
}

static bool step_over_call(pid_t pid, breakpoint_t *bp, unsigned long eip)
{
	/* x86 near call is 5 bytes, so put a temporary breakpoint after it. */
	unsigned long next = eip + 5;
	breakpoint_t temp = {
		.addr = next,
		.saved_word = 0,
		.set = true,
		.enabled = false,
		.sticky = false,
	};

	enable_breakpoint(pid, &temp);

	long result = ptrace(PTRACE_CONT, pid, NULL, NULL);
	ptrace_check(result, "ptrace(PTRACE_CONT)");

	int status;
	if (!wait_for_child(pid, &status)) {
		return false;
	}

	if (WIFSTOPPED(status)) {
		struct user_regs_struct regs;
		get_regs(pid, &regs);
		if ((unsigned long)regs.eip == next + 1) {
			regs.eip = next;
			set_regs(pid, &regs);
			disable_breakpoint(pid, &temp);
		} else {
			disable_breakpoint(pid, &temp);
			if (!handle_breakpoint_stop(pid, bp)) {
				return false;
			}
		}
	}

	return true;
}

static bool step_command(pid_t pid, breakpoint_t *bp)
{
	unsigned long eip = current_eip(pid);
	unsigned char opcode = (unsigned char)(read_word(pid, eip) & 0xff);

	/* 0xe8 is direct x86 call; step over it instead of entering the function. */
	if (opcode == 0xe8) {
		bool alive = step_over_call(pid, bp, eip);
		if (alive) {
			printf("Child stopped at 0x%lx\n", current_eip(pid));
		}
		return alive;
	}

	if (!single_step(pid)) {
		return false;
	}

	printf("Child stopped at 0x%lx\n", current_eip(pid));
	return true;
}

static void print_memory(pid_t pid, unsigned long addr)
{
	unsigned long real_addr = normalize_addr(addr);
	long word = read_word(pid, real_addr);
	printf("0x%lx: 0x%lx (%ld)\n", real_addr, (unsigned long)word, word);
}

static void set_memory(pid_t pid, unsigned long addr, unsigned long value)
{
	unsigned long real_addr = normalize_addr(addr);
	write_word(pid, real_addr, (long)value);
	printf("0x%lx <- 0x%lx (%ld)\n", real_addr, value, (long)value);
}

static void set_eip(pid_t pid, unsigned long addr)
{
	struct user_regs_struct regs;
	get_regs(pid, &regs);
	regs.eip = normalize_addr(addr);
	set_regs(pid, &regs);
	printf("eip <- 0x%lx\n", (unsigned long)regs.eip);
}

static void debugger_loop(pid_t pid)
{
	int status;
	if (!wait_for_child(pid, &status)) {
		return;
	}

	program_base = read_program_base(pid);
	printf("Child stopped at start\n");
	printf("Program base: 0x%lx\n", program_base);

	breakpoint_t bp = { 0 };
	char line[256];

	while (true) {
		printf("dbg> ");
		fflush(stdout);

		if (fgets(line, sizeof(line), stdin) == NULL) {
			break;
		}

		char command[16] = { 0 };
		char argument[128] = { 0 };
		int count = sscanf(line, "%15s %127s", command, argument);

		if (count <= 0) {
			continue;
		}

		if (strcmp(command, "b") == 0 || strcmp(command, "bs") == 0) {
			if (count != 2) {
				printf("Usage: %s <hex-address>\n", command);
				continue;
			}

			unsigned long addr;
			if (!parse_hex(argument, &addr)) {
				printf("Invalid address: %s\n", argument);
				continue;
			}

			set_breakpoint(pid, &bp, addr, strcmp(command, "bs") == 0);
		} else if (strcmp(command, "br") == 0) {
			if (bp.set) {
				clear_breakpoint(pid, &bp);
				printf("Breakpoint removed\n");
			} else {
				printf("No breakpoint set\n");
			}
		} else if (strcmp(command, "s") == 0) {
			if (!step_command(pid, &bp)) {
				break;
			}
		} else if (strcmp(command, "c") == 0) {
			if (!continue_and_wait(pid, &bp)) {
				break;
			}
		} else if (strcmp(command, "p") == 0) {
			if (count != 2) {
				printf("Usage: p <hex-address>\n");
				continue;
			}

			unsigned long addr;
			if (!parse_hex(argument, &addr)) {
				printf("Invalid address: %s\n", argument);
				continue;
			}
			print_memory(pid, addr);
		} else if (strcmp(command, "set") == 0) {
			char value_text[128] = { 0 };
			if (sscanf(line, "%15s %127s %127s", command, argument, value_text) != 3) {
				printf("Usage: set <hex-address> <hex-value>\n");
				continue;
			}

			unsigned long addr;
			unsigned long value;
			if (!parse_hex(argument, &addr) || !parse_hex(value_text, &value)) {
				printf("Invalid set arguments\n");
				continue;
			}
			set_memory(pid, addr, value);
		} else if (strcmp(command, "eip") == 0) {
			if (count != 2) {
				printf("Usage: eip <hex-address>\n");
				continue;
			}

			unsigned long addr;
			if (!parse_hex(argument, &addr)) {
				printf("Invalid address: %s\n", argument);
				continue;
			}
			set_eip(pid, addr);
		} else if (strcmp(command, "q") == 0) {
			kill(pid, SIGKILL);
			waitpid(pid, NULL, 0);
			break;
		} else {
			printf("Unknown command: %s\n", command);
		}
	}
}

static void run_child(char *program)
{
	/* Keep addresses stable between runs; still compile as PIE, not -no-pie. */
	personality(ADDR_NO_RANDOMIZE);

	/* Let the parent trace this process after exec. */
	long result = ptrace(PTRACE_TRACEME, 0, NULL, NULL);
	ptrace_check(result, "ptrace(PTRACE_TRACEME)");

	execl(program, program, (char *)NULL);
	die("execl");
}

int main(int argc, char **argv)
{
	if (argc != 2) {
		fprintf(stderr, "Usage: %s <program>\n", argv[0]);
		return EXIT_FAILURE;
	}

	pid_t pid = fork();
	if (pid == -1) {
		die("fork");
	}

	if (pid == 0) {
		run_child(argv[1]);
		return EXIT_FAILURE;
	}

	debugger_loop(pid);
	return EXIT_SUCCESS;
}
