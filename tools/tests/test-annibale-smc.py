#!/usr/bin/env python3
"""Verify AnnibaleSMCUserClient::externalMethod against 23G90 libSMC.dylib contracts."""
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SMC_SRC = ROOT / "xnu/files/iokit/Kernel/AnnibaleSMC.cpp"


def extract_method(src: str) -> str:
    m = re.search(r"IOReturn\nAppleSMCUserClient::externalMethod\(", src)
    assert m, "externalMethod not found"
    start = m.start()
    brace = src.index("{", start)
    depth, end = 1, brace + 1
    while depth:
        depth += (src[end] == "{") - (src[end] == "}")
        end += 1
    return src[start:end]


def main() -> None:
    src = SMC_SRC.read_text()
    defines = "\n".join(re.findall(r"^#define ANN_SMC_\w+.*$", src, re.M))
    method = extract_method(src)
    harness = f"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

typedef int32_t IOReturn;
#define kIOReturnSuccess     0
#define kIOReturnBadArgument (-536870206)
#define kIOReturnUnsupported (-536870201)

struct IOExternalMethodDispatch {{}};
struct OSObject {{}};
struct IOExternalMethodArguments {{
    const void *structureInput;
    size_t structureInputSize;
    void *structureOutput;
    size_t structureOutputSize;
}};

class AppleSMCUserClient {{
public:
    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
        IOExternalMethodDispatch *dispatch, OSObject *target, void *reference);
}};

{defines}

{method}

static void call_smc(AppleSMCUserClient &uc, uint32_t key, uint8_t cmd, uint8_t out[ANN_SMC_STRUCT_SIZE]) {{
    uint8_t in[ANN_SMC_STRUCT_SIZE];
    memset(in, 0, sizeof(in));
    memset(out, 0xCC, ANN_SMC_STRUCT_SIZE);
    memcpy(in + ANN_SMC_KEY_OFF, &key, sizeof(key));
    in[ANN_SMC_CMD_OFF] = cmd;
    IOExternalMethodArguments args{{in, sizeof(in), out, ANN_SMC_STRUCT_SIZE}};
    assert(uc.externalMethod(2, &args, nullptr, nullptr, nullptr) == kIOReturnSuccess);
    assert(args.structureOutputSize == ANN_SMC_STRUCT_SIZE);
}}

int main() {{
    AppleSMCUserClient uc;
    IOExternalMethodArguments empty{{nullptr, 0, nullptr, 0}};
    assert(uc.externalMethod(0, &empty, nullptr, nullptr, nullptr) == kIOReturnSuccess);
    assert(uc.externalMethod(1, &empty, nullptr, nullptr, nullptr) == kIOReturnSuccess);
    assert(uc.externalMethod(2, &empty, nullptr, nullptr, nullptr) == kIOReturnBadArgument);
    assert(uc.externalMethod(3, &empty, nullptr, nullptr, nullptr) == kIOReturnUnsupported);

    uint8_t out[ANN_SMC_STRUCT_SIZE];

    /* kSMCGetKeyFromIndex must return 0xB8 so libSMC returns -4 and stops enumerating. */
    call_smc(uc, 0, ANN_SMC_CMD_KEY_INDEX, out);
    assert(out[ANN_SMC_STATUS_OFF] == ANN_SMC_INDEX_RANGE_ERR);

    /* '#KEY' info reports 4-byte ui32 readable key. */
    call_smc(uc, ANN_SMC_KEY_COUNT, ANN_SMC_CMD_KEY_INFO, out);
    assert(out[ANN_SMC_STATUS_OFF] == ANN_SMC_OK);
    uint32_t sz = 0, ty = 0;
    memcpy(&sz, out + ANN_SMC_DATASIZE_OFF, sizeof(sz));
    memcpy(&ty, out + ANN_SMC_DATATYPE_OFF, sizeof(ty));
    assert(sz == 4);
    assert(ty == ANN_SMC_TYPE_UI32);
    assert(out[ANN_SMC_DATAATTR_OFF] == ANN_SMC_ATTR_READ);

    /* '#KEY' value reports 0 keys. */
    call_smc(uc, ANN_SMC_KEY_COUNT, ANN_SMC_CMD_READ_KEY, out);
    assert(out[ANN_SMC_STATUS_OFF] == ANN_SMC_OK);
    uint32_t count = 0xFFFFFFFFu;
    memcpy(&count, out + ANN_SMC_BYTES_OFF, sizeof(count));
    assert(count == 0);

    /* Any other key returns kSMCKeyNotFound (0x84). */
    call_smc(uc, 0x52506c74u /* 'RPlt' */, ANN_SMC_CMD_READ_KEY, out);
    assert(out[ANN_SMC_STATUS_OFF] == ANN_SMC_KEY_NOTFOUND);
    call_smc(uc, 0x52506c74u, ANN_SMC_CMD_KEY_INFO, out);
    assert(out[ANN_SMC_STATUS_OFF] == ANN_SMC_KEY_NOTFOUND);

    puts("PASS: AnnibaleSMC externalMethod contract tests passed");
    return 0;
}}
"""
    with tempfile.TemporaryDirectory(prefix="test-annibale-smc-") as td:
        cpp = Path(td) / "test.cpp"
        exe = Path(td) / "test"
        cpp.write_text(harness)
        subprocess.run(["clang++", "-std=c++17", "-Wall", "-Wextra", "-Werror", str(cpp), "-o", str(exe)], check=True)
        subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    main()
