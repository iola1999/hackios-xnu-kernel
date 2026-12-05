#!/usr/bin/env python3
"""Exercise GENI FIFO tail reads and independent M/S completion handling."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
source = (ROOT / "xnu/files/bsd/dev/annibale/annibale_bt_uart.c").read_text()
registers = source[source.index("#define SE_GENI_STATUS"):source.index("static vm_offset_t", source.index("#define SE_GENI_STATUS"))]
def function(signature):
    start = source.index(signature)
    return source[start:source.index("\n}", start) + 2]


stub = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
"""
model = r"""
static const uintptr_t se = 0x10000;
static uint32_t reg[1024], rx_len, rx_fifo_overruns, pops, starts, fifo_word;
static uint8_t rx_buf[4096];
#define NSEC_PER_MSEC 1000000u
static uint32_t uart_oversampling = 16;
static uint64_t ticks = 1;
static bool emulate_timeout;
static unsigned ios_reads, payload_writes, log_count;
static char messages[16][256];
static void us(unsigned n) { ticks += (uint64_t)n * 1000; }
static void delay(unsigned n) { us(n); }
static uint64_t mach_absolute_time(void) { return ticks; }
static void nanoseconds_to_absolutetime(uint64_t n, uint64_t *out) { *out = n; }
static void bt_say(const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    assert(log_count < 16);
    vsnprintf(messages[log_count++], sizeof(messages[0]), format, ap);
    va_end(ap);
}
static uint32_t rd(uintptr_t addr) {
    unsigned off = addr - se;
    if (off == SE_GENI_IOS) {
        ios_reads++;
    }
    if (off == SE_GENI_RX_FIFO) {
        pops++;
        return fifo_word;
    }
    return reg[off / 4];
}
static void wr(uintptr_t addr, uint32_t value) {
    unsigned off = addr - se;
    if (off == SE_GENI_M_CMD0) {
        reg[SE_GENI_STATUS / 4] |= GENI_M_ACTIVE;
    } else if (off == SE_GENI_TX_FIFO) {
        payload_writes++;
        if (emulate_timeout) {
            reg[SE_GENI_IOS / 4] = 2;
            reg[SE_GENI_RX_FIFO_STATUS / 4] = 0x9000002f;
        } else {
            reg[SE_GENI_STATUS / 4] &= ~GENI_M_ACTIVE;
            reg[SE_GENI_M_IRQ_STATUS / 4] |= CMD_DONE;
        }
    } else if (off == SE_GENI_M_CMD_CTRL && value == CMD_CANCEL) {
        reg[SE_GENI_STATUS / 4] &= ~GENI_M_ACTIVE;
        reg[SE_GENI_S_IRQ_STATUS / 4] |= CMD_DONE | S_RX_FIFO_WR_ERR;
    } else if (off == SE_GENI_M_IRQ_CLEAR) {
        reg[SE_GENI_M_IRQ_STATUS / 4] &= ~value;
    } else if (off == SE_GENI_S_IRQ_CLEAR) {
        reg[SE_GENI_S_IRQ_STATUS / 4] &= ~value;
    } else if (off == SE_GENI_S_CMD0) {
        assert(value == (UART_START_READ << OPCODE_SHIFT));
        starts++;
    }
}
"""
cases = r"""
int main(int argc, char **argv) {
    assert(argc == 2);
    if (strcmp(argv[1], "cancel") == 0) {
        reg[SE_GENI_STATUS / 4] = GENI_M_ACTIVE;
        stop_command(SE_GENI_M_CMD_CTRL, GENI_M_ACTIVE);
        assert(annibale_bt_uart_poll() == 0);
        assert(starts == 1 && rx_fifo_overruns == 1);
        assert(annibale_bt_uart_poll() == 0 && starts == 1 && rx_fifo_overruns == 1);
    } else if (!strcmp(argv[1], "trace")) {
        uint8_t command[] = {1, 0, 0xfc, 1, 0x19};
        trace_next_rom_tx = true;
        emulate_timeout = true;
        rx_len = 4093;
        assert(!annibale_bt_uart_write(command, sizeof(command)));
        assert(!trace_next_rom_tx && !tracing_rom_tx && ios_reads == 3 && payload_writes == 2);
        assert(rom_tx_samples[ROM_BEFORE_TX].ios == 0 && rom_tx_samples[ROM_RX_NO_ROOM].ios == 2);
        assert(rom_tx_samples[ROM_RX_NO_ROOM].rx_fifo == 0x9000002f);
        assert(rom_tx_samples[ROM_TX_DEADLINE].status & GENI_M_ACTIVE);
        assert(rom_tx_samples[ROM_RX_NO_ROOM].ticks < rom_tx_samples[ROM_TX_DEADLINE].ticks);
        unsigned first = log_count - 3;
        assert(strstr(messages[first], "ROM TX before-tx") && strstr(messages[first], "cts=1"));
        assert(strstr(messages[first+1], "ROM TX rx-no-room") && strstr(messages[first+1], "cts=0"));
        assert(strstr(messages[first+2], "ROM TX tx-deadline") && strstr(messages[first+2], "buffered=4093"));
        emulate_timeout = false;
        assert(annibale_bt_uart_write(command, sizeof(command)) && ios_reads == 3);
        assert(log_count == first+3 && payload_writes == 4);
        trace_next_rom_tx = true;
        assert(annibale_bt_uart_write(command, sizeof(command)));
        assert(log_count == first+4 && ios_reads == 4 && payload_writes == 6);
        assert(!rom_tx_samples[ROM_RX_NO_ROOM].seen && !rom_tx_samples[ROM_TX_DEADLINE].seen);
    } else {
        for (unsigned room = 1; room <= 3; room++) {
            for (unsigned tail = 1; tail <= 4; tail++) {
                rx_len = sizeof(rx_buf) - room;
                pops = 0;
                fifo_word = 0x44332211;
                reg[SE_GENI_RX_FIFO_STATUS / 4] = 0x80000001u | (tail % 4) << 28;
                unsigned expected = tail <= room ? tail : 0;
                assert(annibale_bt_uart_poll() == expected && pops == !!expected);
                assert(rx_len == sizeof(rx_buf) - room + expected);
                for (unsigned i = 0; i < expected; i++) {
                    assert(rx_buf[sizeof(rx_buf) - room + i] == ((fifo_word >> (i * 8)) & 0xffu));
                }
            }
        }
        rx_len = 4093;
        pops = 0;
        reg[SE_GENI_RX_FIFO_STATUS / 4] = 0x9000002fu;
        assert(annibale_bt_uart_poll() == 0 && pops == 0 && rx_len == 4093);
    }
}
"""
with tempfile.TemporaryDirectory() as tmp:
    unit = Path(tmp) / "uart.c"
    exe = unit.with_suffix("")
    unit.write_text("\n".join([stub, registers, model,
                              source[source.index("enum rom_tx_point {"):source.index("uint32_t\nannibale_bt_uart_get_baud(")],
                              function("static void\nstop_command("),
                              function("void\nannibale_bt_uart_irq_clear("),
                              function("uint32_t\nannibale_bt_uart_poll("),
                              function("void\nannibale_bt_uart_status("),
                              function("static bool\nuart_fifo_write("),
                              function("bool\nannibale_bt_uart_write("), cases]))
    subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                    str(unit), "-o", str(exe)], check=True)
    failures = []
    for case in ("cancel", "tail", "trace"):
        result = subprocess.run([str(exe), case], capture_output=True, text=True)
        if result.returncode:
            failures.append(case + ": " + result.stderr.strip())
    if failures:
        raise AssertionError("\n".join(failures))
print("PASS: independent GENI command completion and FIFO tail reads")
