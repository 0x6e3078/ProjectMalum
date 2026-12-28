#include <assert.h>
#include <stdio.h>
#include "../../drivers/v3d71/metal/compositor/image_inputs.h"

/* CA::OGL::MetalContext::ImageFunction_codes in macOS 27.2.1 */
static const char *const kCodes[] = {
    "src", "xrg", "sar", "sxr", "bra", "brx", "ara", "arx", "blk", "sqr", "cir", "sup",
    "si0", "si1", "rrg", "uec", "ues", "crf", "scf", "ref", "rsd", "scd", "usd", "clr",
    "red", "alp", "ybr", "w30", "fil", "fls", "stk", "sts", "inv", "sa1", "sr1", "srg",
    "ryb", "wht", "grn", "blu", "r3p", "y3p", "dst", "ayc", "byr", "ycp", "dfr", "dfa",
};

int main(void) {
    const unsigned count = sizeof(kCodes) / sizeof(kCodes[0]);
    unsigned known = 0;
    /* The generic and the specialized shader of a draw must read the texture in the same way. */
    for (unsigned i = 0; i < count; ++i) {
        const int input = rv_input_for_function(i);
        assert(input == rv_input_for_name(kCodes[i]));
        known += input != RV_IN_NONE;
    }
    assert(known == sizeof(kImageInputs) / sizeof(kImageInputs[0]));
    assert(rv_input_for_function(count) == RV_IN_NONE && rv_input_for_name("id") == RV_IN_NONE);

    /* Modifiers follow the name. */
    assert(rv_input_for_name("sarM1") == RV_IN_SAR && rv_input_for_name("srcCcl") == RV_IN_SRC);

    /* A picture's byte order or alpha is not optional: none of these is the plain texture. */
    static const char *const kOther[] = {"xrg", "sar", "sxr", "ara", "arx", "inv", "sa1", "sr1", "srg"};
    for (unsigned i = 0; i < sizeof(kOther) / sizeof(kOther[0]); ++i) {
        const int input = rv_input_for_name(kOther[i]);
        assert(input != RV_IN_NONE && input != RV_IN_SRC && RV_IN_TEXTURED(input) && !RV_IN_HAS_ARG(input));
    }
    assert(RV_IN_TEXTURED(RV_IN_DFR) && RV_IN_HAS_ARG(RV_IN_DFR) && RV_IN_HAS_ARG(RV_IN_RRG));
    assert(!RV_IN_TEXTURED(RV_IN_NONE) && !RV_IN_TEXTURED(rv_input_for_function(8)) &&
           !RV_IN_TEXTURED(RV_IN_DST));
    puts("PASS QuartzCore image functions by number and by name");
}
