/* 单线程host实验OSL；只允许目录callback提供表字节，不产生硬件effect。 */
#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <uacpi/kernel_api.h>
#include <uacpi/uacpi.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>
#include <pthread.h>

static void *(*resolve_table)(uint64_t, size_t);
static uint64_t rsdp_address;
static unsigned denied_hardware;

void ones_host_configure(uint64_t rsdp, void *(*resolver)(uint64_t, size_t))
{
    rsdp_address = rsdp;
    resolve_table = resolver;
    denied_hardware = 0;
}
unsigned ones_host_denied_hardware(void) { return denied_hardware; }
uacpi_status ones_host_initialize(void)
{
    return uacpi_initialize(UACPI_FLAG_NO_ACPI_MODE | UACPI_FLAG_BAD_CSUM_FATAL |
                            UACPI_FLAG_BAD_TBL_SIGNATURE_FATAL | UACPI_FLAG_PROACTIVE_TBL_CSUM);
}
uacpi_status ones_host_eval(const char *path, uint64_t *value)
{
    return uacpi_eval_simple_integer(NULL, path, value);
}

uacpi_status uacpi_kernel_get_rsdp(uacpi_phys_addr *out) { *out = rsdp_address; return UACPI_STATUS_OK; }
void *uacpi_kernel_map(uacpi_phys_addr addr, uacpi_size len)
{
    void *result = resolve_table(addr, len);
    return result ? result : UACPI_MAP_FAILED;
}
void uacpi_kernel_unmap(void *addr, uacpi_size len) { (void)addr; (void)len; }
void uacpi_kernel_log(uacpi_log_level level, const char *text)
{
    (void)level;
    fprintf(stderr, "uacpi: %s\n", text);
}
void *uacpi_kernel_alloc(uacpi_size size) { return malloc(size); }
void uacpi_kernel_free(void *ptr) { free(ptr); }
uacpi_u64 uacpi_kernel_get_nanoseconds_since_boot(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000ull + now.tv_nsec;
}
void uacpi_kernel_stall(uacpi_u8 us) { struct timespec t = {0, (long)us * 1000}; nanosleep(&t, NULL); }
void uacpi_kernel_sleep(uacpi_u64 ms)
{
    struct timespec t = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000};
    nanosleep(&t, NULL);
}
uacpi_handle uacpi_kernel_create_mutex(void)
{
    pthread_mutex_t *lock = malloc(sizeof(*lock));
    if (!lock) return NULL;
    if (pthread_mutex_init(lock, NULL)) { free(lock); return NULL; }
    return lock;
}
void uacpi_kernel_free_mutex(uacpi_handle lock) { if (lock) { pthread_mutex_destroy(lock); free(lock); } }
uacpi_status uacpi_kernel_acquire_mutex(uacpi_handle lock, uacpi_u16 timeout)
{
    /* 此fixture不启动worker；非零timeout也不悄悄变成无限等待。 */
    (void)timeout;
    return pthread_mutex_trylock(lock) ? UACPI_STATUS_TIMEOUT : UACPI_STATUS_OK;
}
void uacpi_kernel_release_mutex(uacpi_handle lock) { pthread_mutex_unlock(lock); }
uacpi_handle uacpi_kernel_create_spinlock(void) { return uacpi_kernel_create_mutex(); }
void uacpi_kernel_free_spinlock(uacpi_handle lock) { uacpi_kernel_free_mutex(lock); }
uacpi_cpu_flags uacpi_kernel_lock_spinlock(uacpi_handle lock)
{
    if (pthread_mutex_trylock(lock)) abort();
    return 0;
}
void uacpi_kernel_unlock_spinlock(uacpi_handle lock, uacpi_cpu_flags flags)
{ (void)flags; pthread_mutex_unlock(lock); }
uacpi_interrupt_state uacpi_kernel_disable_interrupts(void) { return 0; }
void uacpi_kernel_restore_interrupts(uacpi_interrupt_state state) { (void)state; }
uacpi_thread_id uacpi_kernel_get_thread_id(void) { return (uacpi_thread_id)1; }
uacpi_handle uacpi_kernel_create_event(void) { return calloc(1, sizeof(unsigned)); }
void uacpi_kernel_free_event(uacpi_handle event) { free(event); }
uacpi_bool uacpi_kernel_wait_for_event(uacpi_handle event, uacpi_u16 timeout)
{ (void)timeout; unsigned *count = event; if (!*count) return UACPI_FALSE; --*count; return UACPI_TRUE; }
void uacpi_kernel_signal_event(uacpi_handle event) { ++*(unsigned *)event; }
void uacpi_kernel_reset_event(uacpi_handle event) { *(unsigned *)event = 0; }

#define DENY() (++denied_hardware, UACPI_STATUS_DENIED)
uacpi_status uacpi_kernel_pci_device_open(uacpi_pci_address address, uacpi_handle *out)
{ (void)address; (void)out; return DENY(); }
void uacpi_kernel_pci_device_close(uacpi_handle handle) { (void)handle; }
#define PCI_READ(bits) \
uacpi_status uacpi_kernel_pci_read##bits(uacpi_handle h, uacpi_size o, uacpi_u##bits *v) \
{ (void)h; (void)o; (void)v; return DENY(); }
#define PCI_WRITE(bits) \
uacpi_status uacpi_kernel_pci_write##bits(uacpi_handle h, uacpi_size o, uacpi_u##bits v) \
{ (void)h; (void)o; (void)v; return DENY(); }
PCI_READ(8) PCI_READ(16) PCI_READ(32)
PCI_WRITE(8) PCI_WRITE(16) PCI_WRITE(32)
uacpi_status uacpi_kernel_io_map(uacpi_io_addr base, uacpi_size len, uacpi_handle *out)
{ (void)base; (void)len; (void)out; return DENY(); }
void uacpi_kernel_io_unmap(uacpi_handle handle) { (void)handle; }
#define IO_READ(bits) \
uacpi_status uacpi_kernel_io_read##bits(uacpi_handle h, uacpi_size o, uacpi_u##bits *v) \
{ (void)h; (void)o; (void)v; return DENY(); }
#define IO_WRITE(bits) \
uacpi_status uacpi_kernel_io_write##bits(uacpi_handle h, uacpi_size o, uacpi_u##bits v) \
{ (void)h; (void)o; (void)v; return DENY(); }
IO_READ(8) IO_READ(16) IO_READ(32)
IO_WRITE(8) IO_WRITE(16) IO_WRITE(32)
uacpi_status uacpi_kernel_handle_firmware_request(uacpi_firmware_request *request)
{ (void)request; return DENY(); }
uacpi_status uacpi_kernel_install_interrupt_handler(uacpi_u32 irq, uacpi_interrupt_handler handler,
                                                   uacpi_handle context, uacpi_handle *out)
{ (void)irq; (void)handler; (void)context; (void)out; return DENY(); }
uacpi_status uacpi_kernel_uninstall_interrupt_handler(uacpi_interrupt_handler handler, uacpi_handle handle)
{ (void)handler; (void)handle; return DENY(); }
uacpi_status uacpi_kernel_schedule_work(uacpi_work_type type, uacpi_work_handler handler, uacpi_handle context)
{ (void)type; (void)handler; (void)context; return DENY(); }
uacpi_status uacpi_kernel_wait_for_work_completion(void) { return UACPI_STATUS_OK; }
