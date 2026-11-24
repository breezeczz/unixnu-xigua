/* Optional polling delay for pre-BSD CDC diagnostics. Normal operation keeps
 * XNU's delay(), which may block when CPU idle latency is not yet known. */
static unsigned xigua_usb_spin_mode;
void vermeer_usb_debug_allow_sleep(void);

static uint64_t
xigua_usb_counter_frequency(void)
{
    uint64_t value;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(value) :: "memory");
    return value;
}

static uint64_t
xigua_usb_counter_now(void)
{
    uint64_t value;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(value) :: "memory");
    return value;
}

static uint64_t
xigua_usb_counter_relax(void)
{
    uint64_t value;
    __asm__ volatile("yield\n\tisb\n\tmrs %0, cntvct_el0" : "=r"(value) :: "memory");
    return value;
}

static void
xigua_usb_poll_delay(unsigned usec)
{
    if (__atomic_load_n(&xigua_usb_spin_mode, __ATOMIC_ACQUIRE) != 1) {
        delay(usec);
        return;
    }
    if (usec == 0) return;
    uint64_t frequency = xigua_usb_counter_frequency();
    if (frequency == 0 || frequency > 0xffffffffu) {
        panic("XIGUA USB: invalid CNTFRQ for early polling");
    }
    uint64_t ticks = (frequency * usec + 999999u) / 1000000u;
    uint64_t start = xigua_usb_counter_now();
    while (xigua_usb_counter_relax() - start < ticks) {}
}

/* Called by the existing BSD startup hook before its already-started check.
 * The same controller/polling owner continues; only the delay policy changes. */
void
vermeer_usb_debug_allow_sleep(void)
{
    __atomic_store_n(&xigua_usb_spin_mode, 0, __ATOMIC_RELEASE);
}
