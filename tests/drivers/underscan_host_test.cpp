#include "display_underscan.hpp"
#include "display_modes.hpp"
#include "hvs_plane.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>

using namespace ravyn::display;
using underscan::Area;
using underscan::Setting;

static bool same(Area a, Area b) {
    return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}

static bool same(scanout::Rect a, scanout::Rect b) {
    return a.x == b.x && a.y == b.y && a.width == b.width && a.height == b.height;
}

static Setting parsed(const char *text) {
    Setting s{};
    assert(underscan::parse(text, text + strlen(text), s));
    return s;
}

static bool rejected(const char *text) {
    Setting s{};
    return !underscan::parse(text, text + strlen(text), s) && s.none();
}

static void parsing() {
    assert(parsed("5").permille == 50 && parsed("2.5").permille == 25 && parsed("25").permille == 250);
    const auto hv = parsed("48,27");
    assert(hv.left == 48 && hv.right == 48 && hv.top == 27 && hv.bottom == 27 && !hv.permille);
    const auto edges = parsed("10,20,30,40");
    assert(edges.left == 10 && edges.top == 20 && edges.right == 30 && edges.bottom == 40);
    assert(parsed("0").none());
    for (const char *bad :
         {"", "26", "2.55", "2.", ".5", "-1", "1,2,3", "1,2,3,4,5", "5%", "1.5,2", "9999", "a"})
        assert(rejected(bad));

    Setting s{};
    const char *args = "-v malum_underscan_ui=0 malum_underscan1=3 malum_underscan=2.5 debug=0x14e";
    assert(underscan::from_boot_args(args, "malum_underscan", s) == underscan::Arg::Set && s.permille == 25);
    assert(underscan::from_boot_args(args, "malum_underscan1", s) == underscan::Arg::Set && s.permille == 30);
    assert(underscan::from_boot_args("malum_underscan", "malum_underscan", s) == underscan::Arg::Absent);
    assert(underscan::from_boot_args("malum_underscan=x", "malum_underscan", s) == underscan::Arg::Invalid);
    assert(s.none());
    assert(underscan::from_boot_args(nullptr, "malum_underscan", s) == underscan::Arg::Absent);
    // cmdline.txt ends in a newline; a later source only replaces the setting when it names it.
    const char *cmdline = "root=PARTUUID=x malum_underscan=32,18\n";
    assert(underscan::from_boot_args(cmdline, "malum_underscan", s) == underscan::Arg::Set);
    assert(s.left == 32 && s.top == 18 && s.right == 32 && s.bottom == 18);
    assert(underscan::from_boot_args("quiet", "malum_underscan", s) == underscan::Arg::Absent &&
           s.left == 32);
    puts("PASS underscan boot-arg forms");
}

static void areas() {
    assert(same(underscan::visible_area(1920, 1080, {}), {0, 0, 1920, 1080}));
    assert(same(underscan::visible_area(1920, 1080, parsed("5")), {48, 27, 1824, 1026}));
    assert(same(underscan::visible_area(3840, 2160, parsed("2.5")), {48, 27, 3744, 2106}));
    // Uneven edges keep the output's aspect, centred in what the edges leave.
    assert(same(underscan::visible_area(1920, 1080, parsed("0,0,192,0")), {0, 54, 1728, 972}));
    assert(same(underscan::visible_area(1920, 1080, parsed("64,36")), {64, 36, 1792, 1008}));
    // Less than half of a dimension would need more than the HVS's 1/2 scale.
    assert(same(underscan::visible_area(1920, 1080, parsed("500,0")), {0, 0, 1920, 1080}));
    assert(same(underscan::visible_area(1920, 1080, parsed("960,0,960,0")), {0, 0, 1920, 1080}));
    puts("PASS underscan visible areas");
}

static void destinations() {
    using underscan::is_underscan_destination;
    assert(!is_underscan_destination({0, 0, 1920, 1080}, 1920, 1080));
    assert(!is_underscan_destination({}, 1920, 1080));
    assert(is_underscan_destination({48, 27, 1824, 1026}, 1920, 1080));
    assert(is_underscan_destination({240, 135, 1440, 810}, 1920, 1080));
    assert(!is_underscan_destination({241, 136, 1438, 808}, 1920, 1080)); // below 0.75
    assert(!is_underscan_destination({0, 0, 1824, 1026}, 1920, 1080));    // not centred
    assert(!is_underscan_destination({100, 27, 1824, 1026}, 1920, 1080));
    assert(!is_underscan_destination({48, 27, 1824, 1080}, 1920, 1080)); // leaves the output
    puts("PASS underscan swap destinations");
}

static void layouts() {
    const Raster native{1920, 1080, 7680};
    const scanout::Rect none{0, 0, 1920, 1080};
    auto l = underscan::layout(1920, 1080, {}, none, {});
    assert(same(l.outer, {0, 0, 1920, 1080}) && same(l.desktop, l.outer));
    l = underscan::layout(1920, 1080, parsed("5"), none, native);
    assert(same(l.outer, {48, 27, 1824, 1026}) && same(l.desktop, l.outer));
    // The slider alone scales the desktop; the cursor already arrives in output pixels.
    l = underscan::layout(1920, 1080, {}, {96, 54, 1728, 972}, native);
    assert(same(l.outer, {0, 0, 1920, 1080}) && same(l.desktop, {96, 54, 1728, 972}));
    // Both: the slider's rectangle inside the boot-arg area.
    l = underscan::layout(1920, 1080, parsed("5"), {96, 54, 1728, 972}, native);
    assert(same(l.desktop, {139, 78, 1642, 924}));
    // A 2x backing store cannot shrink further: leave the output whole.
    l = underscan::layout(1920, 1080, parsed("5"), none, {3840, 2160, 15360});
    assert(same(l.outer, {0, 0, 1920, 1080}) && same(l.desktop, l.outer));
    // A source exactly the target's size must not alias the firmware plane.
    l = underscan::layout(1920, 1080, parsed("5"), none, {1824, 1026, 7296});
    assert(same(l.desktop, {49, 27, 1822, 1026}));
    puts("PASS underscan layouts");
}

static void cursors() {
    const Area outer = underscan::visible_area(1920, 1080, parsed("5"));
    assert(same(underscan::cursor_rect({0, 0, 1920, 1080}, 1920, 1080, {-5, 7, 32, 32}, 64, 64),
                {-5, 7, 32, 32}));
    assert(same(underscan::cursor_rect(outer, 1920, 1080, {0, 0, 64, 64}, 64, 64), {48, 27, 61, 61}));
    assert(
        same(underscan::cursor_rect(outer, 1920, 1080, {1919, 1079, 64, 64}, 64, 64), {1871, 1052, 61, 61}));
    assert(same(underscan::cursor_rect(outer, 1920, 1080, {-10, -10, 32, 32}, 64, 64), {38, 17, 32, 32}));
    puts("PASS underscan cursor mapping");
}

static void planes() {
    assert(underscan::shift_position(0, 48, 27) == (27u << 16 | 48u));
    assert(underscan::shift_position(135u << 16, 48, 27) == (162u << 16 | 48u));
    for (bool d0 : {false, true}) {
        const uint32_t base[] = {d0 ? 0x490cc007u : 0x6000c007u,
                                 0,
                                 d0 ? 0xfff0u : 0x4000fff0u,
                                 (1439u << 16) | 2559u,
                                 0,
                                 0x1000801,
                                 0xabc00000,
                                 10240};
        const auto area = underscan::visible_area(2560, 1440, parsed("5"));
        assert(same(area, {64, 36, 2432, 1368}));
        const hvs::Desktop desktop(base, {2560, 1440, 10240}, area.width, area.height, 0, 0x6c0);
        assert(desktop.size > 9 && desktop.words[desktop.size - 1] == hvs::end);
        assert(desktop.words[3] == ((1367u << 16) | 2431u) && desktop.words[4] == ((1439u << 16) | 2559u));
        assert(underscan::shift_position(desktop.words[1], area.x, area.y) == (36u << 16 | 64u));
    }
    puts("PASS underscan desktop plane");
}

static void scan_information() {
    modes::AvTiming td;
    const modes::TimingEntry m{1000, 1920, 1080,      60000, 280,  88,   44,  45,
                               4,    5,    148500000, true,  true, true, true};
    modes::build_av_timing(m, td);
    assert(td.tail[2] == 0);
    modes::build_av_timing(m, td, modes::ScanInformation::Overscanned);
    // IOAVVideoTimingElement::copyProperties publishes IsOverscanned from offset 76.
    uint32_t word = 0;
    memcpy(&word, reinterpret_cast<const uint8_t *>(&td) + 76, sizeof(word));
    assert(word == 1 && td.tail[0] == 148500000);
    puts("PASS timing scan information");
}

int main() {
    parsing();
    areas();
    destinations();
    layouts();
    cursors();
    planes();
    scan_information();
    return 0;
}
