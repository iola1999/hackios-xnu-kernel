#!/usr/bin/env python3
"""Exercise the loader's USB startup with injected firmware failures."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
LOADER = ROOT / "xnuloader"
PRELUDE = r"""
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "efi.h"

static efi_boot_services *BS;
static void print(const char *fmt, ...) { (void)fmt; }
"""

HARNESS = r"""
enum { OK, LOCATE, START, RX, TX };
static int failure;
static unsigned signals, locates, starts, allocs;
static uint8_t fake_buffers[2][USB_CHUNK];
static usb_device_protocol protocol;

static efi_status create_event(uint32_t type, uint64_t tpl,
    void (*notify)(void *, void *), const void *ctx, const efi_guid *guid, void **event)
{
    *event = &protocol;
    return 0;
}

static efi_status signal_event(void *event)
{
    signals++;
    return 0;
}

static efi_status close_event(void *event) { return 0; }

static efi_status locate(const efi_guid *guid, void *registration, void **interface)
{
    locates++;
    if (failure == LOCATE) return EFI_ERROR_BIT;
    *interface = &protocol;
    return 0;
}

static efi_status start_ex(usb_device_descriptor_set *set)
{
    assert(set->device_descriptor && set->ss_device_descriptor);
    starts++;
    return failure == START ? EFI_ERROR_BIT : 0;
}

static efi_status allocate(uint64_t size, void **buffer)
{
    assert(size == 1024 * 1024);
    unsigned index = allocs++ % 2;
    if (failure == (index == 0 ? RX : TX)) return EFI_ERROR_BIT;
    *buffer = fake_buffers[index];
    return 0;
}

#define CHECK(expr) do { \
    if (!(expr)) { fprintf(stderr, "%s: %s\n", argv[1], #expr); return 1; } \
} while (0)

int main(int argc, char **argv)
{
    efi_boot_services services = {
        .create_event_ex = create_event, .signal_event = signal_event,
        .close_event = close_event, .locate_protocol = locate,
    };
    BS = &services;
    protocol.start_ex = start_ex;
    protocol.allocate_transfer_buffer = allocate;
    assert(argc == 2);
    const char *cases[] = { "ready", "locate", "start", "rx", "tx" };
    while (failure <= TX && strcmp(argv[1], cases[failure])) failure++;
    assert(failure <= TX);

    if (failure == LOCATE) {
        CHECK(!usb_start());
        CHECK(USB == NULL && signals == 1 && locates == 1 && starts == 0 && allocs == 0);
        failure = OK;
    }
    unsigned expected_locates = locates + 1;
    CHECK(usb_start() == (failure == OK));
    CHECK(signals == expected_locates && locates == expected_locates && starts == 1);
    unsigned expected_allocs = failure == START ? 0 : failure == RX ? 1 : 2;
    CHECK(allocs == expected_allocs);
    if (failure == OK) {
        CHECK(USB == &protocol && usb_rx_buf == fake_buffers[0] && usb_tx_buf == fake_buffers[1]);
    } else {
        CHECK(USB == NULL && usb_rx_buf == NULL && usb_tx_buf == NULL);
    }

    int ready = failure == OK;
    failure = OK;
    CHECK(usb_start() == ready);
    CHECK(signals == expected_locates && locates == expected_locates && starts == 1 && allocs == expected_allocs);
    CHECK(USB == (ready ? &protocol : NULL));
    printf("%s: passed\n", argv[1]);
    return 0;
}
"""


def main():
    source = (LOADER / "loader_06_usb_entry.inc").read_text()
    startup = source[source.index("#define USB_EP_OUT"):source.index('#include "loader_06a_screen_ui.inc"')]
    with tempfile.TemporaryDirectory(prefix="loader-usb-start-") as directory:
        c_file = Path(directory) / "test.c"
        binary = Path(directory) / "test"
        c_file.write_text(PRELUDE + startup + HARNESS)
        subprocess.run(["cc", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                        "-Wno-unused-variable", "-fsanitize=address,undefined",
                        "-I", str(LOADER), str(c_file), "-o", str(binary)], check=True)
        results = [subprocess.run([str(binary), case], timeout=5).returncode
                   for case in ("ready", "locate", "start", "rx", "tx")]
    return int(any(results))


if __name__ == "__main__":
    raise SystemExit(main())
