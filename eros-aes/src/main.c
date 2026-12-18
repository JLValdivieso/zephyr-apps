#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <stdint.h>

#define REG32(addr) (*(volatile uint32_t *)(addr))

// EROS memory map (sw/linker/link.ld.tpl):
//   0x0306_0000 - 0x0306_FFFF  RAM bank 0: code (entry 0x0306_0180)
//   0x0307_0000 - 0x0307_FFBF  RAM bank 1: data, heap and stack from the bottom
//   0x0307_C000                signature block (AES_app/main.c, SIGNATURE)
//   0x0307_C100                fault injection words (AES_app/aes.c)
//   0x0307_E000                safe copy (checkpoint: registers + stack)
//   0x0308_0000                EROS CSRs (Safe_wrapper_ctrl_regs.h)
#define EROS_BASE_ADDR 0x03080000
#define EROS_ENTRY     0x03060180
#define EROS_SAFE_COPY 0x0307E000
#define EROS_SIG_BASE  0x0307C000
#define EROS_SIG(n)    REG32(EROS_SIG_BASE + ((n) * 4))
#define EROS_SIG_WORDS 8
#define EROS_INJ(n)    REG32(0x0307C100 + ((n) * 4))

#define SAFE_CONFIGURATION       REG32(EROS_BASE_ADDR + 0x0000)
#define DMR_MASK                 REG32(EROS_BASE_ADDR + 0x0004)
#define MASTER_CORE              REG32(EROS_BASE_ADDR + 0x0008)
#define CRITICAL_SECTION         REG32(EROS_BASE_ADDR + 0x000C)
#define START                    REG32(EROS_BASE_ADDR + 0x0010)
#define EXTERNAL_DEBUG_REQ       REG32(EROS_BASE_ADDR + 0x0014)
#define INITIAL_SYNC_MASTER      REG32(EROS_BASE_ADDR + 0x0018)
#define END_SW_ROUTINE           REG32(EROS_BASE_ADDR + 0x001C)
#define ENTRY_ADDRESS            REG32(EROS_BASE_ADDR + 0x0020)
#define SAFE_COPY_ADDRESS        REG32(EROS_BASE_ADDR + 0x0024)
#define INTERRUPT_CONTROLLER     REG32(EROS_BASE_ADDR + 0x0028)
#define EROS_STATUS              REG32(EROS_BASE_ADDR + 0x002C)
#define DMR_REC                  REG32(EROS_BASE_ADDR + 0x0030)
#define INITIAL_STACK_ADDR       REG32(EROS_BASE_ADDR + 0x0034)
#define PREEMPTIVE_CONTEXT_ADDR  REG32(EROS_BASE_ADDR + 0x0038)
#define PREEMPTIVE_CTRL_STATUS   REG32(EROS_BASE_ADDR + 0x003C)

#define SIG_MAIN_REACHED   0xDEADBEEF
#define SIG_DONE_OK        0xCAFEBABE
#define SIG_DONE_FAIL      0xDEAD0BAD

static const uint8_t expected_ct[16] = {
    0x3a, 0xd7, 0x7b, 0xb4, 0x0d, 0x7a, 0x36, 0x60,
    0xa8, 0x9e, 0xca, 0xf3, 0x24, 0x66, 0xef, 0x97
};

static uint32_t le_word(const uint8_t *b)
{
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
          ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static void dump_signature(const char *when)
{
    printk("\n--- SIGNATURE (%s) ---\n", when);
    for (int i = 0; i < EROS_SIG_WORDS; i++) {
        printk("  SIG[%d] = %08X\n", i, EROS_SIG(i));
    }
}

static void dump_eros_regs(void)
{
    printk("\n=== EROS CSR DUMP ===\n");
    printk("SAFE_CONFIGURATION   : 0x%08X\n", SAFE_CONFIGURATION);
    printk("DMR_MASK             : 0x%08X\n", DMR_MASK);
    printk("MASTER_CORE          : 0x%08X\n", MASTER_CORE);
    printk("CRITICAL_SECTION     : 0x%08X\n", CRITICAL_SECTION);
    printk("START                : 0x%08X\n", START);
    printk("EXTERNAL_DEBUG_REQ   : 0x%08X\n", EXTERNAL_DEBUG_REQ);
    printk("INITIAL_SYNC_MASTER  : 0x%08X\n", INITIAL_SYNC_MASTER);
    printk("END_SW_ROUTINE       : 0x%08X\n", END_SW_ROUTINE);
    printk("ENTRY_ADDRESS        : 0x%08X\n", ENTRY_ADDRESS);
    printk("SAFE_COPY_ADDRESS    : 0x%08X\n", SAFE_COPY_ADDRESS);
    printk("INTERRUPT_CONTROLLER : 0x%08X\n", INTERRUPT_CONTROLLER);
    printk("EROS_STATUS          : 0x%08X\n", EROS_STATUS);
    printk("DMR_REC              : 0x%08X\n", DMR_REC);
    printk("INITIAL_STACK_ADDR   : 0x%08X\n", INITIAL_STACK_ADDR);
    printk("PREEMPT_CONTEXT_ADDR : 0x%08X\n", PREEMPTIVE_CONTEXT_ADDR);
    printk("PREEMPT_CTRL_STATUS  : 0x%08X\n", PREEMPTIVE_CTRL_STATUS);
}

static void eros_reset(void)
{
    START = 0x0;
    SAFE_CONFIGURATION = 0x0;
    // Must be 0: the EROS FSM does not start while a preemption is pending
    PREEMPTIVE_CTRL_STATUS = 0x0;
    END_SW_ROUTINE = 0x0;
    for (int i = 0; i < EROS_SIG_WORDS; i++) {
        EROS_SIG(i) = 0x00000000;
    }
}

static void eros_launch(void)
{
    DMR_MASK = 0x5;
    MASTER_CORE = 0x1;
    SAFE_CONFIGURATION = 0x0;
    SAFE_COPY_ADDRESS = EROS_SAFE_COPY;
    ENTRY_ADDRESS = EROS_ENTRY;
    INTERRUPT_CONTROLLER = 0x0;
    START = 0x1;
}

static void run_eros_aes_test(void)
{
    printk("=====================================\n");
    printk("  EROS AES CHECK FROM ZEPHYR (BAO VM)\n");
    printk("=====================================\n");

    eros_reset();
    dump_signature("after reset, before START");

    printk("\nBefore START:\n");
    dump_eros_regs();

    EROS_INJ(0) = 0x1;
    EROS_INJ(1) = 0x0;

    printk("\nLaunching EROS AES demo...\n");
    eros_launch();

    uint32_t guard = 0;
    const uint32_t TIMEOUT = 10000000u;
    uint32_t rec_seen = 0;

    while (guard++ < TIMEOUT) {
        if (DMR_REC != 0) {
            rec_seen = DMR_REC;
            break;
        }
        if (EROS_SIG(6) == SIG_DONE_OK || EROS_SIG(6) == SIG_DONE_FAIL)
            break;
    }
    printk("DMR_REC (captured at detection): 0x%08X (%s)\n",
           rec_seen, rec_seen != 0 ? "RECOVERY HAPPENED" : "no recovery");

    dump_eros_regs();
    dump_signature("after completion");

    /* Decode and verify the signature block */
    uint32_t sig0 = EROS_SIG(0);
    uint32_t ok   = EROS_SIG(1);
    uint32_t r0   = EROS_SIG(2);
    uint32_t r1   = EROS_SIG(3);
    uint32_t r2   = EROS_SIG(4);
    uint32_t r3   = EROS_SIG(5);
    uint32_t sig6 = EROS_SIG(6);

    uint32_t e0 = le_word(&expected_ct[0]);
    uint32_t e1 = le_word(&expected_ct[4]);
    uint32_t e2 = le_word(&expected_ct[8]);
    uint32_t e3 = le_word(&expected_ct[12]);

    printk("\n=== SIGNATURE BLOCK ===\n");
    printk("SIG[0] main reached : 0x%08X (%s)\n", sig0,
           sig0 == SIG_MAIN_REACHED ? "OK" : "BAD");
    printk("SIG[1] ok flag      : 0x%08X\n", ok);
    printk("SIG[6] completion   : 0x%08X (%s)\n", sig6,
           sig6 == SIG_DONE_OK ? "DONE-OK" :
           sig6 == SIG_DONE_FAIL ? "DONE-FAIL" : "TIMEOUT/NONE");

    printk("\n=== CIPHERTEXT: EXPECTED vs READ ===\n");
    printk("        EXPECTED      READ        MATCH\n");
    printk("word0 : 0x%08X    0x%08X    %s\n", e0, r0, e0 == r0 ? "yes" : "NO");
    printk("word1 : 0x%08X    0x%08X    %s\n", e1, r1, e1 == r1 ? "yes" : "NO");
    printk("word2 : 0x%08X    0x%08X    %s\n", e2, r2, e2 == r2 ? "yes" : "NO");
    printk("word3 : 0x%08X    0x%08X    %s\n", e3, r3, e3 == r3 ? "yes" : "NO");

    int ct_match = (e0 == r0) && (e1 == r1) && (e2 == r2) && (e3 == r3);
    int verdict  = (sig0 == SIG_MAIN_REACHED) && (sig6 == SIG_DONE_OK) &&
                   (ok == 1u) && ct_match;

    printk("\n=====================================\n");
    printk("  VERDICT: %s\n", verdict ? "PASS" : "FAIL");
    printk("=====================================\n");
}

int main(void)
{
    printk("Zephyr Ready\n");
    // printk("Networking initialized\n");

    run_eros_aes_test();

    return 0;
}