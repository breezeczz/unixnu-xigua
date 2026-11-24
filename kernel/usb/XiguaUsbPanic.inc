/* Panic diagnostics on the existing configured CDC endpoints. The caller is
 * the sole boot CPU with interrupts masked. Keep the scheduler and root I/O
 * locks out of this path, and let the original panic continue afterwards. */
#include <kern/processor.h>
void vermeer_usb_panic_flush(void);
void
vermeer_usb_panic_flush(void)
{
    if (processor_count != 1 || !u.regs || !u.dma || !u.configured || !u.dtr || u.failed) return;
    uint64_t start, now, frequency, saved_daif;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(start));
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    if (frequency != 19200000) return;
    __asm__ volatile("mrs %0, daif\n\tmsr daifset, #0xf\n\tisb" : "=r"(saved_daif) :: "memory");
    xigua_usb_panicking = true;
    for (unsigned tries = 0; tries < 1000000; ++tries) {
        unsigned count = rd(GEVNTCOUNT) & 0xffff;
        if (count > EVENT_SIZE || (count & 3)) break;
        if (count) {
            sync_dma(EVENTS, EVENT_SIZE);
            for (unsigned i = 0; i < count && !u.failed; i += 4) {
                uint32_t value = *(volatile uint32_t *)(u.dma + u.pos);
                u.pos = (u.pos + 4) % EVENT_SIZE;
                u.events++;
                event(value);
            }
            wr(GEVNTCOUNT, count);
        }
        if (u.failed) break;
        transmit();
        __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(now));
        if (now - start >= 2 * frequency) break;
        __asm__ volatile("yield");
    }
    __asm__ volatile("msr daif, %0\n\tisb" :: "r"(saved_daif) : "memory");
}
