#!/usr/bin/env python3
"""Host ASan+UBSan test of the kernel log's tail (loader_log_copy_tail in loader_return.c).

The ring as loader_log_put_locked() fills it, against a plain copy of everything written: the saved log has to
end with what was written last, before the ring has turned, after, and once loader_log_linearize() has run.
"""
from pathlib import Path
import re
import subprocess
import tempfile

SOURCE = (Path(__file__).resolve().parents[2] / "xnu/files/osfmk/arm64/loader_return.c").read_text()


def function(name):
    return re.search(r"^static \w+\n" + name + r"\(.*?^}\n", SOURCE, re.M | re.S)[0]


TEST = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define LOADER_LOG_SIZE 1024
#define LOADER_LOG_HEAD 100
#define LOADER_LOG_RING 300
static char loader_log[LOADER_LOG_SIZE];
static uint32_t loader_log_len, loader_log_ring_at;
static bool loader_log_wrapped, loader_log_linear;
""" + "\n".join(function(n) for n in ("loader_log_put_locked", "loader_log_reverse", "loader_log_linearize",
                                       "loader_log_copy_tail")) + r"""
int main(void) {
    static char all[4096];
    unsigned checks = 0;
    for (unsigned total = 0; total <= 1500; total++) {
        if (total) { all[total - 1] = (char)('0' + total * 7 % 75); loader_log_put_locked(all[total - 1]); }
        for (uint32_t want = 0; want <= 400; want += total % 5 ? 57 : 1) {
            char *to = NULL, room[401]; to = room; memset(room, 0, sizeof(room));
            uint32_t got = loader_log_copy_tail(to, want);
            uint32_t have = loader_log_wrapped ? LOADER_LOG_RING : total;
            assert(got == MIN(want, have) && !memcmp(to, all + total - got, got) && room[got] == 0);
            checks++;
        }
    }
    loader_log_linearize();
    loader_log_put_locked('!');
    char to[120];
    assert(loader_log_copy_tail(to, 101) == 101 && to[100] == '!' && !memcmp(to, all + 1400, 100));
    printf("the log's tail: %u cuts before and after the ring turns, and once it is straightened\n", checks);
}
"""

with tempfile.TemporaryDirectory(prefix="loader-log-tail-") as scratch:
    c = Path(scratch) / "tail.c"
    c.write_text(TEST)
    subprocess.run(["/usr/bin/cc", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=all", "-o", str(c.with_suffix("")), str(c)], check=True)
    subprocess.run([str(c.with_suffix(""))], check=True)
