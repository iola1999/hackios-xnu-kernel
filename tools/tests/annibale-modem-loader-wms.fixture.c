#define NSEC_PER_SEC 1000000000u
enum { SLOT_WMS };
struct qmi_svc_slot { bool online, queried; uint16_t next_txn; };
static struct qmi_svc_slot qmi_slots[1];
static uint64_t mach_absolute_time(void) { return 0; }
static void clock_interval_to_deadline(uint32_t interval, uint32_t scale, uint64_t *deadline)
{
    *deadline = (uint64_t)interval * scale;
}
static int modem_qmi_send(unsigned slot, uint16_t msg, const void *tlvs, uint16_t len)
{
    (void)slot; (void)msg; (void)tlvs; (void)len;
    assert(0);
    return EINVAL;
}
