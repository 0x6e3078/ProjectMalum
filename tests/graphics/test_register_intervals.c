/* Exercise the exact patched Mesa sources, including the two file-local
 * helpers. No diagnostic interface is exported by the driver.
 */
#include "util/register_allocate.c"
#include "broadcom/compiler/vir_register_allocate.c"

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); \
        exit(1); \
    } \
} while (0)

/* 8192 nodes fit in the 4 MiB triangular lookup table. The next
 * allocation doubles the graph and drops the table. */
enum { DenseLimit = 8192, Temps = 128 };

static struct ra_graph *graph(struct ra_regs *regs, struct ra_class *cl, unsigned count)
{
    struct ra_graph *g = ra_alloc_interference_graph(regs, count);
    for (unsigned n = 0; n < count; ++n)
        ra_set_node_class(g, n, cl);
    return g;
}

static void check_intervals(struct ra_regs *regs, struct ra_class *cl, unsigned trial)
{
    struct v3d_device_info dev = { .ver = 71 };
    int start[Temps], end[Temps];
    /* V3D 7.1 reserves node zero for implicit RF0 writes. */
    unsigned nodes = trial & 1 ? DenseLimit + 1 : Temps + 1;
    struct ra_graph *g = graph(regs, cl, nodes);
    struct v3d_compile c = {
        .devinfo = &dev, .g = g, .num_temps = Temps,
        .temp_start = start, .temp_end = end,
    };

    /* Unsorted intervals, equal starts, touching endpoints, zero-length
     * definitions and unused temporaries. */
    for (unsigned i = 0; i < Temps; ++i) {
        start[i] = (i * 47 + trial * 17) % 67;
        end[i] = start[i] + (trial * 31 + 13 * i) % 11;
        if ((trial + i) % 13 == 0) {
            start[i] = 1 << 30;
            end[i] = -1;
        }
    }

    add_live_edges(&c);
    add_live_edges(&c);
    CHECK(ra_allocate(g));
    for (unsigned i = 0; i < Temps; ++i) {
        unsigned neighbors = 0;
        for (unsigned j = 0; j < Temps; ++j) {
            if (i == j)
                continue;
            /* Independent all-pairs reference for Mesa's interference rule. */
            bool overlap = start[i] < end[j] && start[j] < end[i];
            CHECK(ra_test_adjacency_bit(g, i + 1, j + 1) == overlap);
            if (overlap) {
                CHECK(ra_get_node_reg(g, i + 1) != ra_get_node_reg(g, j + 1));
                ++neighbors;
            }
        }
        CHECK(g->nodes[i + 1].adjacency.size == neighbors);
    }
    ralloc_free(g);
}

static void check_growth(struct ra_regs *regs, struct ra_class *cl)
{
    struct ra_graph *g = graph(regs, cl, DenseLimit);
    unsigned last = DenseLimit - 1;
    CHECK(g->adjacency);
    ra_add_node_interference(g, 0, last);
    unsigned added = ra_add_node(g, cl);
    CHECK(!g->adjacency);
    CHECK(ra_test_adjacency_bit(g, last, 0));
    ra_add_node_interference(g, last, 0);
    CHECK(g->nodes[0].adjacency.size == 1);
    ra_add_node_interference(g, last, added);
    ra_reset_node_interference(g, last);
    CHECK(!ra_test_adjacency_bit(g, 0, last));
    CHECK(!ra_test_adjacency_bit(g, added, last));
    ra_add_node_interference(g, added, 0);
    CHECK(ra_allocate(g));
    CHECK(ra_get_node_reg(g, 0) != ra_get_node_reg(g, added));
    ralloc_free(g);
}

int main(void)
{
    struct ra_regs *regs = ra_alloc_reg_set(NULL, 64, false);
    struct ra_class *cl = ra_alloc_reg_class(regs);
    for (unsigned i = 0; i < 64; ++i)
        ra_class_add_reg(cl, i);
    ra_set_finalize(regs, NULL);
    for (unsigned trial = 0; trial < 64; ++trial)
        check_intervals(regs, cl, trial);
    check_growth(regs, cl);
    ralloc_free(regs);
    puts("PASS live intervals, register assignments and sparse graph growth");
    return 0;
}
