/* Minimal bionic dynamic-executable startup for the 32-bit VENC helper.
 * Mirrors the NDK crtbegin_dynamic.o entry: call __libc_init() with the
 * raw stack pointer and main(), then let bionic run constructors and exit. */
typedef __builtin_va_list va_list;

extern void __libc_init(void *raw_args, void (*onexit)(void),
			int (*slingshot)(int, char **, char **),
			void *structors);
extern int main(int argc, char **argv, char **envp);

static void *t800_structors[3];

__attribute__((naked)) void _start(void)
{
	__asm__ volatile("mov r0, sp\n\tb _start_main");
}

void _start_main(void *raw_args)
{
	__libc_init(raw_args, 0, main, t800_structors);
}
