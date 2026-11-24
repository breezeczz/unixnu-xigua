/* The bootstrap thread may poll before BSD can host the normal worker. This
 * mode keeps the existing controller, DMA and event parser until the BSD hook
 * hands that same state to one worker. It never reports a worker for this path. */
extern volatile uint32_t xigua27_usb_phase;
extern void xigua_boot_stage(const char *);
static void usb_thread(void *, wait_result_t);
int vermeer_usb_debug_boot_poll_selected(void);
void vermeer_usb_debug_finish_early_poll(void);

static bool
xigua_usb_poll_once(void)
{
    unsigned count=rd(GEVNTCOUNT)&0xffff;
    if (count>EVENT_SIZE || (count&3)) { fail("event ring size/alignment");return false; }
    if (count) {
        sync_dma(EVENTS,EVENT_SIZE);
        for (unsigned i=0;i<count && !u.failed;i+=4) {
            uint32_t e=*(volatile uint32_t *)(u.dma+u.pos);
            u.pos=(u.pos+4)%EVENT_SIZE;u.events++;
            event(e);
        }
        wr(GEVNTCOUNT,count);
    }
    transmit();
    return true;
}

static void
xigua_usb_start_worker(unsigned from_boot_poll)
{
    if (!u.poll_ready || u.failed || u.worker_attempted) return;
    u.worker_attempted=true;
    thread_t thread;
    if (kernel_thread_start(usb_thread,NULL,&thread)!=KERN_SUCCESS) {
        fail("poll thread creation");wr(DCTL,rd(DCTL)&~RUN);u.poll_ready=false;return;
    }
    xigua27_usb_phase=from_boot_poll ? 13 : 10;
    if (u.prebsd_probe) xigua_boot_stage(from_boot_poll
        ? "USB BSD worker created" : "USB controller phase 10");
    thread_deallocate(thread);
    printf("XIGUA USB: running; DMA=%llx; Windows serial XIGUADBG001; awaiting enumeration\n",u.pa);
}

static void
xigua_usb_boot_poll(void)
{
    uint64_t frequency=xigua_usb_counter_frequency();
    if (frequency==0 || frequency>0xffffffffu) panic("XIGUA USB: invalid boot-poll CNTFRQ");
    uint64_t start=xigua_usb_counter_now();
    do {
        if (u.failed || __atomic_load_n(&system_inshutdown,__ATOMIC_ACQUIRE) ||
            !xigua_usb_poll_once()) break;
        xigua_usb_poll_delay(1000);
    } while (xigua_usb_counter_now()-start < 3*frequency);
    if (u.failed || __atomic_load_n(&system_inshutdown,__ATOMIC_ACQUIRE)) {
        u.poll_ready=false;
        wr(DEVTEN,0);wr(DCTL,rd(DCTL)&~RUN);
    }
    printf("XIGUA USB: boot poll ended cfg=%u dtr=%u events=%u failed=%u\n",
           (unsigned)u.configured,(unsigned)u.dtr,u.events,(unsigned)u.failed);
}

int
vermeer_usb_debug_boot_poll_selected(void)
{
    return u.early_polled;
}

void
vermeer_usb_debug_finish_early_poll(void)
{
    if (!u.early_polled) return;
    u.early_polled=false;
    xigua_usb_start_worker(1);
}
