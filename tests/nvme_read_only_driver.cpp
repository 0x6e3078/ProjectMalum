// SPDX-License-Identifier: MIT
/* Every opcode against core/kext/nvme_read_only.hpp; tests/test_nvme_read_only.py */
#include "nvme_read_only.hpp"

#include <cstdio>
#include <set>

using malum::nvme::read_only::may_run;

int main() {
    const std::set<int> admin{0x01, 0x02, 0x05, 0x06, 0x09, 0x0A}, io{0x00, 0x02};
    int wrong = 0;
    for (int opcode = 0; opcode < 256; ++opcode)
        for (const uint32_t cdw10 : {0u, 0x0Cu, 0x7FFFFFFFu}) {
            wrong += may_run(true, uint8_t(opcode), cdw10) != (admin.count(opcode) != 0);
            wrong += may_run(false, uint8_t(opcode), cdw10) != (io.count(opcode) != 0);
        }
    for (const uint32_t cdw10 : {0x80000000u, 0x8000000Cu, 0xFFFFFFFFu})
        wrong += may_run(true, 0x09u, cdw10); /* Set Features that would stay */
    std::printf("%s, %d wrong\n", wrong ? "FAILED" : "ok", wrong);
    return wrong != 0;
}
