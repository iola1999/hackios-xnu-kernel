#!/usr/bin/env python3
"""Check annibale_bt_hci_adapt.inc: the HCI command and event changes between 23G90 bluetoothd and the WCN7850.

The include is compiled on its own against a small ring and lock fixture (ASan + UBSan). Cases:
- LE_Set_Event_Mask: bit 40 is cleared (and bit 9 set) unless the controller reported PAwR (LE features 43/44);
  bluetoothd's own mask from p6-ref2 (7f fa 86 3f ff f3 0b 00) is the first input.
- Setup/Accept_Synchronous_Connection: CVSD 0x0060 and transparent voice settings become the enhanced commands with
  Linux hci_enhanced_setup_sync()'s values and data path 0, only when octet 29 lists both enhanced commands; other
  voice settings and lengths pass unchanged; Command Status comes back under the host's opcode once per rewrite;
  HCI Reset forgets outstanding rewrites.
"""
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
INC = ROOT / "xnu/files/bsd/dev/annibale/annibale_bt_hci_adapt.inc"

HARNESS = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define BT_RING 4096u
#define bt_say(...) ((void)0)
typedef int lck_mtx_t;
static lck_mtx_t lock_obj, *bt_ring_lock = &lock_obj;
static bool locked;
static void lck_mtx_lock(lck_mtx_t *l) { assert(l == bt_ring_lock && !locked); locked = true; }
static void lck_mtx_unlock(lck_mtx_t *l) { assert(l == bt_ring_lock && locked); locked = false; }
static uint8_t bt_ring[BT_RING];

#include "annibale_bt_hci_adapt.inc"

static uint8_t out[4 + 255];

static uint32_t tx(const uint8_t *p, uint32_t n) { return bt_hci_adapt_tx(p, n, out); }

static void rx_frame(const uint8_t *ev, uint32_t n, uint32_t start)
{
	for (uint32_t i = 0; i < n; i++) bt_ring[(start + i) % BT_RING] = ev[i];
	locked = true;
	bt_hci_adapt_rx(start, n);
	locked = false;
}

static uint8_t ring_at(uint32_t at) { return bt_ring[at % BT_RING]; }

static void features(uint8_t byte5)
{
	const uint8_t ev[15] = {4, 0x0e, 12, 1, 0x03, 0x20, 0, 0xff, 0x59, 0xff, 0x7f, 0x0f, byte5, 0, 0};
	rx_frame(ev, sizeof(ev), 0);
}

static void commands(uint8_t octet29)
{
	uint8_t ev[3 + 0x44] = {4, 0x0e, 0x44, 1, 0x02, 0x10, 0};
	ev[7 + 29] = octet29;
	rx_frame(ev, sizeof(ev), BT_RING - 20);   /* straddles the ring end */
}

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint32_t le16(const uint8_t *p) { return p[0] | p[1] << 8; }

static void check_enhanced(const uint8_t *legacy, uint32_t link, uint8_t air, uint8_t host, uint32_t bw, uint8_t unit)
{
	const uint8_t *f = legacy + 4 + link, *e = out + 4 + link;
	assert(out[0] == 1 && out[3] == link + 57);
	assert(!memcmp(out + 4, legacy + 4, link));
	assert(!memcmp(e, f, 8));
	assert(e[8] == air && !e[9] && !e[10] && !e[11] && !e[12] && e[13] == air && !e[14] && !e[17]);
	assert(le16(e + 18) == 60 && le16(e + 20) == 60);
	assert(le32(e + 22) == bw && le32(e + 26) == bw);
	assert(e[30] == host && e[35] == host && !e[31] && !e[39]);
	assert(le16(e + 40) == 16 && le16(e + 42) == 16);
	assert(e[44] == 2 && e[45] == 2 && !e[46] && !e[47]);
	assert(!e[48] && !e[49] && e[50] == unit && e[51] == unit);
	assert(e[52] == f[8] && e[53] == f[9] && e[54] == f[13] && e[55] == f[14] && e[56] == f[12]);
}

int main(void)
{
	/* LE event mask, features unknown: bluetoothd's bit 40 is cleared; bit 9 was set already */
	const uint8_t mask[] = {1, 0x01, 0x20, 8, 0x7f, 0xfa, 0x86, 0x3f, 0xff, 0xf3, 0x0b, 0x00};
	assert(tx(mask, sizeof(mask)) == sizeof(mask));
	assert(out[9] == 0xf2 && out[5] == 0xfa && !memcmp(out, mask, 9) && !memcmp(out + 10, mask + 10, 2));
	/* without PAwR the same; with bit 9 clear it is set in bit 40's place */
	features(0x65);
	uint8_t no_v1[sizeof(mask)];
	memcpy(no_v1, mask, sizeof(mask));
	no_v1[5] = 0xf8;
	assert(tx(no_v1, sizeof(no_v1)) == sizeof(no_v1) && out[5] == 0xfa && out[9] == 0xf2);
	/* a mask without bit 40 and one with PAwR (bit 43 or 44) pass unchanged */
	uint8_t plain[sizeof(mask)];
	memcpy(plain, mask, sizeof(mask));
	plain[9] = 0xf2;
	assert(tx(plain, sizeof(plain)) == 0);
	features(0x08);
	assert(tx(mask, sizeof(mask)) == 0);
	features(0x10);
	assert(tx(mask, sizeof(mask)) == 0);
	assert(bt_hci_adapt.le_mask_edits == 2);
	/* a short or glued write is not one command and is left alone */
	assert(tx(mask, 11) == 0);
	uint8_t glued[2 * sizeof(mask)];
	memcpy(glued, mask, sizeof(mask));
	memcpy(glued + sizeof(mask), mask, sizeof(mask));
	assert(tx(glued, sizeof(glued)) == 0);

	/* Setup_Synchronous_Connection: unchanged until the controller lists both enhanced commands */
	const uint8_t setup[] = {1, 0x28, 0x04, 17, 0x0b, 0x00, 0x40, 0x1f, 0, 0, 0x40, 0x1f, 0, 0, 0x0d, 0x00,
	    0x60, 0x00, 0x02, 0xbf, 0x03};
	assert(tx(setup, sizeof(setup)) == 0);
	commands(0x08);
	assert(!bt_hci_adapt.enhanced_sco && tx(setup, sizeof(setup)) == 0);
	commands(0x18);
	assert(bt_hci_adapt.enhanced_sco);
	assert(tx(setup, sizeof(setup)) == 4 + 59 && out[1] == 0x3d && out[2] == 0x04);
	check_enhanced(setup, 2, 0x02, 0x04, 16000, 16);
	assert(bt_hci_adapt.pending_setup == 1 && bt_hci_adapt.sco_rewrites == 1);

	/* its Command Status goes back as 0x0428, once */
	const uint8_t status[] = {4, 0x0f, 4, 0, 1, 0x3d, 0x04};
	rx_frame(status, sizeof(status), BT_RING - 6);
	assert(ring_at(BT_RING - 1) == 0x28 && ring_at(BT_RING) == 0x04 && bt_hci_adapt.pending_setup == 0);
	rx_frame(status, sizeof(status), 100);
	assert(ring_at(105) == 0x3d);

	/* Accept with transparent air coding: 0x043e, host-coded data, transport unit 1 */
	const uint8_t accept[] = {1, 0x29, 0x04, 21, 1, 2, 3, 4, 5, 6, 0x40, 0x1f, 0, 0, 0x40, 0x1f, 0, 0, 0x08, 0x00,
	    0x63, 0x00, 0x02, 0x80, 0x03};
	assert(tx(accept, sizeof(accept)) == 4 + 63 && out[1] == 0x3e && out[2] == 0x04);
	check_enhanced(accept, 6, 0x03, 0x03, 8000, 1);
	/* a refusal by Command Complete is renamed too */
	const uint8_t refused[] = {4, 0x0e, 4, 1, 0x3e, 0x04, 0x12};
	rx_frame(refused, sizeof(refused), 200);
	assert(ring_at(204) == 0x29 && bt_hci_adapt.pending_accept == 0);

	/* u-law air coding, 8-bit samples or a wrong length pass unchanged */
	uint8_t other[sizeof(setup)];
	memcpy(other, setup, sizeof(setup));
	other[16] = 0x61;
	assert(tx(other, sizeof(other)) == 0);
	other[16] = 0x40;
	assert(tx(other, sizeof(other)) == 0);
	uint8_t longer[sizeof(setup) + 1];
	memcpy(longer, setup, sizeof(setup));
	longer[3] = 18;
	longer[sizeof(setup)] = 0;
	assert(tx(longer, sizeof(longer)) == 0);

	/* HCI Reset forgets a rewrite whose status will not come */
	assert(tx(setup, sizeof(setup)) == 4 + 59 && bt_hci_adapt.pending_setup == 1);
	const uint8_t reset[] = {1, 0x03, 0x0c, 0};
	assert(tx(reset, sizeof(reset)) == 0 && bt_hci_adapt.pending_setup == 0);
	rx_frame(status, sizeof(status), 300);
	assert(ring_at(305) == 0x3d);

	/* other events and ACL frames are never touched */
	const uint8_t acl[] = {2, 0x40, 0x20, 2, 0, 0x3d, 0x04};
	rx_frame(acl, sizeof(acl), 400);
	assert(ring_at(405) == 0x3d);
	assert(!locked);
	puts("PASS: LE event mask bit 40, enhanced voice link commands and their status (ASan+UBSan)");
	return 0;
}
"""


def main() -> int:
    with tempfile.TemporaryDirectory(prefix="bt-hci-adapt-") as td:
        c = Path(td) / "adapt.c"
        exe = Path(td) / "adapt"
        c.write_text(HARNESS)
        subprocess.run(["clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                        "-fsanitize=address,undefined", "-I", str(INC.parent), str(c), "-o", str(exe)], check=True)
        return subprocess.run([str(exe)]).returncode


if __name__ == "__main__":
    sys.exit(main())
