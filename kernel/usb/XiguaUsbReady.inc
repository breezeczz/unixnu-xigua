/* Readonly cross-thread observation. Only the existing USB owner publishes
 * its configured/DTR/failure transitions. No request or hardware access. */
static unsigned xigua_usb_ready_state;
static void xigua_usb_publish_ready(void){
    __atomic_store_n(&xigua_usb_ready_state,u.configured&&u.dtr&&!u.failed,__ATOMIC_RELEASE);
}
unsigned xigua_usb_debug_ready(void){
    if (__atomic_load_n(&system_inshutdown,__ATOMIC_ACQUIRE)) return 0;
    unsigned foundation = 0;
    if (PE_parse_boot_argn("xigua27-foundation-only", &foundation, sizeof(foundation)) && foundation == 1)
        return __atomic_load_n(&xigua_usb_ready_state,__ATOMIC_ACQUIRE);
    return 1;
}
