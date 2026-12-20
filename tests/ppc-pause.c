/* POSIX integration probe for the QEMU-UAE 3.8 PPC plugin ABI.
 * cc -std=c11 -O2 -Wall -Wextra -Werror tests/ppc-pause.c -o ppc-pause-test -ldl -pthread
 * ./ppc-pause-test /absolute/path/to/qemu-uae.so
 * Status 124 means a plugin call failed to return within the process deadline.
 */
#define _POSIX_C_SOURCE 200809L
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* The Linux ABI declarations used here come from uae/{ppc,qemu,log}.h. */
enum { RUNNING = 1, PAUSED = 2, ACQUIRE = 3, RELEASE = 4 };
typedef struct {
    uint32_t start, size;
    void *memory;
    char *name;
    uint32_t alias;
} PPCMemoryRegion;
static void (*set_state)(int), (*reset)(void), (*flush_jit)(void);
static bool (*in_cpu_thread)(void);
static int (*bql)(int);

#define ROM UINT32_C(0xfff00000)
#define ROM_ALIAS UINT32_C(0xffe00000)
#define IO UINT32_C(0x00f60000)
#define STOP_PPC 0x10  /* CSIII_REG_RESET: clear P5_PPC_RESET */
#define RESET_PPC 0x90 /* CSIII_REG_RESET: P5_SET_CLEAR | P5_PPC_RESET */
#define IDLE_PPC 0x11  /* enable interrupts and enter b . */
#define REWRITE_ALIAS 0x12
#define HOST_PAGE_MAX (64 * 1024)
static _Alignas(HOST_PAGE_MAX) uint32_t rom[2 * HOST_PAGE_MAX / 4];
static atomic_uint idle_entered, alias_before, alias_after;
static atomic_uint boots, beats, command, mmio_waiting, pause_entered;
static atomic_uint pause_acquired, reboot_resumed, self_stopped;
static _Thread_local bool racing_pause;

static _Noreturn void fail(const char *why)
{
    fprintf(stderr, "FAIL: %s\n", why);
    _Exit(1);
}

static uint64_t now_ms(void)
{
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t))
        fail("clock_gettime");
    return (uint64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void sleep_ms(unsigned ms)
{
    struct timespec t = { ms / 1000, (ms % 1000) * 1000000L };
    while (nanosleep(&t, &t) && errno == EINTR) {}
}

static bool await(const atomic_uint *value, unsigned minimum, unsigned ms)
{
    uint64_t end = now_ms() + ms;
    do {
        if (atomic_load(value) >= minimum)
            return true;
        sleep_ms(1);
    } while (now_ms() < end);
    return false;
}

static void *watchdog(void *unused)
{
    (void)unused;
    sleep_ms(5000);
    _Exit(124);
}

static void *symbol(void *plugin, const char *name)
{
    void *ptr = dlsym(plugin, name);
    if (!ptr)
        fail(name);
    return ptr;
}

static void log_message(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    if (racing_pause) {
        /* Signal only the off-vCPU pauser's own log calls. */
        if (!strcmp(fmt, "QEMU: Set state %d\n"))
            atomic_store(&pause_entered, 1);
        if (!strcmp(fmt, "QEMU: Set state %d (lock acquired)\n"))
            atomic_store(&pause_acquired, 1);
    }
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

static bool read_mmio(uint32_t addr, uint32_t *value, int size)
{
    if (addr != IO + 12 || size != 1)
        fail("unexpected guest MMIO read");
    *value = atomic_exchange(&command, 0);
    return true;
}

static bool write_mmio(uint32_t addr, uint32_t value, int size)
{
    if (addr == IO + 4 && size == 4 && value == 1) {
        atomic_fetch_add(&boots, 1);
    } else if (addr == IO + 8 && size == 4) {
        atomic_fetch_add(&beats, 1);
    } else if (addr == IO + 16 && size == 4) {
        atomic_store(&idle_entered, 1);
    } else if (addr == IO + 20 && size == 4) {
        atomic_store(&alias_before, value);
    } else if (addr == IO + 24 && size == 4) {
        atomic_store(&alias_after, value);
    } else if (addr == IO && size == 1) {
        if (!in_cpu_thread())
            fail("guest reset-register write did not run on the vCPU thread");
        if (value == STOP_PPC) {
            set_state(PAUSED);
            atomic_store(&self_stopped, 1);
            return true;
        }
        if (value != RESET_PPC)
            fail("unexpected value written to reset register");
        /* Pin the vCPU in its real MMIO callback, but let the host take
         * the BQL and issue its stop request before we reset and resume.
         * On the patched plugin, reacquiring the BQL after its acquired
         * log necessarily follows submission of the stop request. The
         * published baseline has only the pre-lock log; give it time to
         * enter its wait, and don't accept a pass without a confirmed race.
         */
        bql(RELEASE);
        atomic_store(&mmio_waiting, 1);
        if (!await(&pause_entered, 1, 500))
            fail("host never entered the in-flight pause");
        (void)await(&pause_acquired, 1, 100);
        bql(ACQUIRE);
        reset();
        set_state(RUNNING);
        atomic_store(&reboot_resumed, 1);
    } else {
        fail("unexpected guest MMIO write");
    }
    return true;
}

static uint32_t guest_word(uint32_t value)
{
    uint8_t bytes[] = { value >> 24, value >> 16, value >> 8, value };
    uint32_t word;
    memcpy(&word, bytes, sizeof(word));
    return word;
}

static void load_guest(void)
{
    static const uint32_t code[] = {
        0x3c6000f6, /* lis   r3,0xf6       -- IO base */
        0x38800001, /* li    r4,1 */
        0x90830004, /* stw   r4,4(r3)      -- reset vector reached */
        0x38840001, /* loop: addi r4,r4,1 */
        0x90830008, /* stw   r4,8(r3)      -- heartbeat */
        0x88a3000c, /* lbz   r5,12(r3)     -- host's one-shot command */
        0x2c050000, /* cmpwi r5,0 */
        0x4182fff0, /* beq   loop */
        0x2c050012, /* cmpwi r5,0x12 */
        0x4182021c, /* beq   0x340         -- rewrite code via ROM alias */
        0x2c050011, /* cmpwi r5,0x11 */
        0x4182000c, /* beq   idle_cmd */
        0x98a30000, /* stb   r5,0(r3)      -- write CSIII_REG_RESET */
        0x4bffffd8, /* b     loop */
        0x7d8000a6, /* idle_cmd: mfmsr r12 */
        0x618c8000, /* ori   r12,r12,0x8000 -- enable external interrupts */
        0x7d800124, /* mtmsr r12 */
        0x4c00012c, /* isync */
        0x90830010, /* stw   r4,16(r3)      -- entering idle loop */
        0x480001b4, /* b     0x300 */
    };
    static const uint32_t rewrite[] = {
        0x48000041, /* bl    0x380          -- translate and execute the callee */
        0x90c30014, /* stw   r6,20(r3)      -- report the old result */
        0x3ce0ffe0, /* lis   r7,0xffe0      -- ROM alias */
        0x3d0038c0, /* lis   r8,0x38c0 */
        0x61080002, /* ori   r8,r8,2        -- li r6,2 */
        0x91070380, /* stw   r8,0x380(r7)   -- change callee through the alias */
        0x4c00012c, /* isync */
        0x48000025, /* bl    0x380          -- must execute the new code */
        0x90c30018, /* stw   r6,24(r3)      -- report the new result */
        0x4bfffda8, /* b     loop */
    };
    for (size_t i = 0; i < sizeof(code) / sizeof(*code); ++i)
        rom[0x100 / 4 + i] = guest_word(code[i]);
    for (size_t i = 0; i < sizeof(rewrite) / sizeof(*rewrite); ++i)
        rom[0x340 / 4 + i] = guest_word(rewrite[i]);
    rom[0x300 / 4] = guest_word(0x48000000); /* b . */
    rom[0x304 / 4] = guest_word(0x4bfffe08); /* b loop */
    rom[0x380 / 4] = guest_word(0x38c00001); /* li r6,1 */
    rom[0x384 / 4] = guest_word(0x4e800020); /* blr */
}

static unsigned quiet(void)
{
    unsigned n = atomic_load(&beats);
    sleep_ms(25);
    if (atomic_load(&beats) != n)
        fail("guest kept executing after pause");
    return n;
}

static void resume_after(unsigned n)
{
    set_state(RUNNING);
    if (!await(&beats, n + 1, 500))
        fail("guest did not resume");
}

static void host_reset(void)
{
    bql(ACQUIRE);
    reset();
    bql(RELEASE);
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: %s /absolute/path/to/qemu-uae.so\n", argv[0]);
        return 2;
    }
    pthread_t timer;
    if (pthread_create(&timer, NULL, watchdog, NULL))
        fail("starting watchdog");
    void *plugin = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!plugin)
        fail(dlerror());

    void (*version)(int *, int *, int *) = symbol(plugin, "qemu_uae_version");
    void (*init)(void) = symbol(plugin, "qemu_uae_init");
    void (*start)(void) = symbol(plugin, "qemu_uae_start");
    bool (*cpu_init)(const char *, uint32_t) = symbol(plugin, "ppc_cpu_init");
    void (*map)(PPCMemoryRegion *, int) = symbol(plugin, "ppc_cpu_map_memory");
    void (**log_hook)(const char *, ...) = symbol(plugin, "uae_log");
    bool (**read_hook)(uint32_t, uint32_t *, int) = symbol(plugin, "uae_ppc_io_mem_read");
    bool (**write_hook)(uint32_t, uint32_t, int) = symbol(plugin, "uae_ppc_io_mem_write");
    set_state = symbol(plugin, "ppc_cpu_set_state");
    reset = symbol(plugin, "ppc_cpu_reset");
    flush_jit = symbol(plugin, "ppc_cpu_flush_jit");
    in_cpu_thread = symbol(plugin, "qemu_uae_ppc_in_cpu_thread");
    bql = symbol(plugin, "qemu_uae_lock");
    *log_hook = log_message;
    *read_hook = read_mmio;
    *write_hook = write_mmio;

    int major, minor, revision;
    version(&major, &minor, &revision);
    fprintf(stderr, "PPC plugin ABI %d.%d.%d\n", major, minor, revision);
    if (major != 3 || minor < 8)
        fail("incompatible PPC plugin ABI");
    init();
    if (!cpu_init("604e;cacheop_nofault", 0))
        fail("initializing 604e with a model option");
    load_guest();
    PPCMemoryRegion regions[] = {
        { ROM, sizeof(rom), rom, "probe ROM", 0 },
        { ROM_ALIAS, HOST_PAGE_MAX, rom, "probe ROM alias", 0 },
        { IO, 4096, NULL, "probe MMIO", 0 },
    };
    map(regions, sizeof(regions) / sizeof(*regions));
    host_reset();
    start();
    set_state(RUNNING);
    if (!await(&beats, 1, 500) || atomic_load(&boots) != 1)
        fail("guest did not boot and produce a heartbeat after first resume");

    fprintf(stderr, "Testing guest code rewritten through a RAM alias\n");
    atomic_store(&command, REWRITE_ALIAS);
    if (!await(&alias_after, 1, 500) ||
        atomic_load(&alias_before) != 1 || atomic_load(&alias_after) != 2)
        fail("guest code rewritten through its alias did not take effect");

    fprintf(stderr, "Testing pause, resume, and paused reset\n");
    set_state(PAUSED);
    resume_after(quiet());
    set_state(PAUSED);
    unsigned n = quiet();
    host_reset();
    if (quiet() != n || atomic_load(&boots) != 1)
        fail("reset ran guest code before resume");
    resume_after(n);
    if (atomic_load(&boots) != 2)
        fail("resume after reset did not restart from the reset vector");

    fprintf(stderr, "Testing PPC-triggered self-pause\n");
    atomic_store(&command, STOP_PPC);
    if (!await(&self_stopped, 1, 500))
        fail("vCPU did not return from self-pause");
    resume_after(quiet());

    fprintf(stderr, "Testing host pause and resume with the guest parked\n");
    atomic_store(&command, IDLE_PPC);
    if (!await(&idle_entered, 1, 500))
        fail("guest did not enter the idle loop");
    n = quiet();
    set_state(PAUSED);
    if (quiet() != n)
        fail("paused guest left the idle loop");
    set_state(RUNNING);
    if (quiet() != n)
        fail("resume took the guest out of its idle loop without an interrupt");

    fprintf(stderr, "Testing host rewriting the guest's idle branch\n");
    /* As with an m68k write to shared code, QEMU does not see this store. */
    __atomic_store_n(&rom[0x300 / 4], guest_word(0x48000004), __ATOMIC_RELEASE);
    flush_jit();
    if (!await(&beats, n + 1, 500))
        fail("the guest stayed idle after its branch was rewritten");

    fprintf(stderr, "Testing host pause vs PPC-triggered MMIO reboot\n");
    atomic_store(&command, RESET_PPC);
    if (!await(&mmio_waiting, 1, 500))
        fail("guest did not enter the reset register callback");
    racing_pause = true;
    set_state(PAUSED);
    racing_pause = false;
    if (!atomic_load(&reboot_resumed) || !atomic_load(&pause_acquired))
        fail("pause returned without a confirmed in-flight reboot");
    n = quiet();
    set_state(PAUSED);
    if (quiet() != n)
        fail("repeated pause allowed a guest heartbeat");
    resume_after(n);
    set_state(PAUSED);
    quiet();

    fprintf(stderr, "PASS: startup, RAM alias rewrite, pause, reset, and idle-branch rewrite\n");
    /* The plugin owns live threads until process exit; never dlclose it. */
    _Exit(0);
}
