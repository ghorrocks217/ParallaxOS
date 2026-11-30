
typedef unsigned int uint32_t;

static const char message[] =
    "Hello from a real ELF executable running in Ring 3!\n";

static inline int syscall(
    uint32_t number,
    uint32_t arg1,
    uint32_t arg2
) {
    int result;

    __asm__ volatile (
        "int $0x80"
        : "=a"(result)
        : "a"(number), "b"(arg1), "c"(arg2)
        : "memory", "cc"
    );

    return result;
}

__attribute__((noreturn))
void _start(void) {
    syscall(1, (uint32_t)message, 0);
    syscall(2, 0, 0);
    syscall(0, 42, 0);

    for (;;)
        __asm__ volatile("hlt");
}
