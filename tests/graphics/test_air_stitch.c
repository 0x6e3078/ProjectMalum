/* test_air_stitch.c - AIR reflection (src/air_stitch.c) against Apple's compiler.
 *
 * usage: test_air_stitch <dir>   (dir as written by tests/air_stitch/stitch_oracle.m)
 *  - <dir>/<n>/<function>.bc + <function>.refl: the stitching reflection built from the AIR
 *    must equal Apple's byte for byte;
 *  - <dir>/<n>/<function>.fcbc + <function>.fcs: the function constants read from the AIR
 *    must equal Metal's -functionConstantsDictionary (index, MTLDataType, required, name). */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../drivers/v3d71/air2v3d/runtime/air_stitch.h"

static void *
slurp(const char *path, size_t *n)
{
   FILE *f = fopen(path, "rb");
   if (!f)
      return NULL;
   fseek(f, 0, SEEK_END);
   long len = ftell(f);
   fseek(f, 0, SEEK_SET);
   void *b = malloc(len > 0 ? (size_t)len : 1);
   if (b && len > 0 && fread(b, 1, (size_t)len, f) != (size_t)len) {
      free(b);
      b = NULL;
   }
   fclose(f);
   *n = len > 0 ? (size_t)len : 0;
   return b;
}

/* bytes of a reflection blob that carry data: the 0x50-byte header and the MTLPSBIN section */
static size_t
used(const void *blob, size_t n)
{
   const unsigned char *b = blob;
   if (n < 0x50)
      return n;
   size_t len = 0;
   for (int k = 7; k >= 0; k--)
      len = len << 8 | b[0x18 + k];
   return 0x50 + len <= n ? 0x50 + len : n;
}

static int
cmp_decl(const void *a, const void *b)
{
   const struct mf_air_fc_decl *x = a, *y = b;
   return x->index < y->index ? -1 : x->index > y->index;
}

/* "index dt required name" lines (sorted by index), as the oracle writes them */
static int
check_constants(const char *set, const char *fn, const void *bc, size_t nb, const char *fcs)
{
   static struct mf_air_fc_decl d[256];
   char err[256], mine[16384], line[160];
   const int n = mf_air_function_constant_decls(bc, nb, d, 256, err, sizeof(err));
   if (n < 0) {
      printf("FAIL %s/%s constants: %s\n", set, fn, err);
      return 0;
   }
   qsort(d, (size_t)(n < 256 ? n : 256), sizeof(d[0]), cmp_decl);
   size_t at = 0;
   mine[0] = '\0';
   for (int i = 0; i < n && i < 256; i++) {
      snprintf(line, sizeof(line), "%03u %u %d %s\n", d[i].index, d[i].data_type, d[i].required, d[i].name);
      if (at + strlen(line) < sizeof(mine)) {
         memcpy(mine + at, line, strlen(line) + 1);
         at += strlen(line);
      }
      if (mf_air_fc_dt_size(d[i].data_type) != d[i].size) {
         printf("FAIL %s/%s constant %s: size %u, MTLDataType %u has %u\n", set, fn, d[i].name, d[i].size,
                d[i].data_type, mf_air_fc_dt_size(d[i].data_type));
         return 0;
      }
   }
   if (strcmp(mine, fcs)) {
      printf("FAIL %s/%s constants differ from Metal's:\n--- AIR\n%s--- Metal\n%s", set, fn, mine, fcs);
      return 0;
   }
   return 1;
}

int
main(int argc, char **argv)
{
   if (argc < 2) {
      fprintf(stderr, "usage: test_air_stitch <dir>\n");
      return 2;
   }
   int pass = 0, fail = 0, fcpass = 0, fcfail = 0;
   DIR *top = opendir(argv[1]);
   if (!top) {
      fprintf(stderr, "test_air_stitch: no %s\n", argv[1]);
      return 1;
   }
   struct dirent *sd;
   while ((sd = readdir(top))) {
      if (sd->d_name[0] == '.')
         continue;
      char sub[1024];
      snprintf(sub, sizeof(sub), "%s/%s", argv[1], sd->d_name);
      DIR *d = opendir(sub);
      if (!d)
         continue;
      struct dirent *e;
      while ((e = readdir(d))) {
         const size_t l = strlen(e->d_name);
         if (l > 5 && !strcmp(e->d_name + l - 5, ".fcbc")) {
            char fn[512], bcp[1400], fcsp[1400];
            snprintf(fn, sizeof(fn), "%.*s", (int)(l - 5), e->d_name);
            snprintf(bcp, sizeof(bcp), "%s/%s", sub, e->d_name);
            snprintf(fcsp, sizeof(fcsp), "%s/%s.fcs", sub, fn);
            size_t nb = 0, nf = 0;
            void *b = slurp(bcp, &nb), *f = slurp(fcsp, &nf);
            char *fs = f ? realloc(f, nf + 1) : NULL;
            if (fs)
               fs[nf] = '\0';
            if (!b || !fs) {
               printf("FAIL %s/%s: missing files\n", sd->d_name, fn);
               ++fcfail;
            } else if (check_constants(sd->d_name, fn, b, nb, fs)) {
               ++fcpass;
            } else {
               ++fcfail;
            }
            free(b);
            free(fs ? fs : f);
            continue;
         }
         if (l < 4 || strcmp(e->d_name + l - 3, ".bc"))
            continue;
         char fn[512], bc[1400], refl[1400];
         snprintf(fn, sizeof(fn), "%.*s", (int)(l - 3), e->d_name);
         snprintf(bc, sizeof(bc), "%s/%s", sub, e->d_name);
         snprintf(refl, sizeof(refl), "%s/%s.refl", sub, fn);
         size_t nb = 0, nr = 0, no = 0;
         void *b = slurp(bc, &nb), *r = slurp(refl, &nr), *o = NULL;
         char err[256];
         if (!b || !r) {
            printf("FAIL %s/%s: missing files\n", sd->d_name, fn);
            ++fail;
         } else if (mf_air_stitching_reflection(b, nb, fn, &o, &no, err, sizeof(err))) {
            printf("FAIL %s/%s: %s\n", sd->d_name, fn, err);
            ++fail;
         } else if (no != nr || memcmp(o, r, used(r, nr))) {
            /* the bytes padding Apple's blob to 8 are not initialised by its compiler */
            size_t at = 0;
            while (at < no && at < nr && ((unsigned char *)o)[at] == ((unsigned char *)r)[at])
               ++at;
            printf("FAIL %s/%s: %zu bytes vs Apple's %zu, first difference at 0x%zx\n",
                   sd->d_name, fn, no, nr, at);
            ++fail;
         } else {
            ++pass;
         }
         free(b);
         free(r);
         free(o);
      }
      closedir(d);
   }
   closedir(top);
   printf("test_air_stitch: %d/%d PASS\n", pass, pass + fail);
   printf("test_air_stitch: function constants %d/%d PASS\n", fcpass, fcpass + fcfail);
   return fail || fcfail || !pass || !fcpass ? 1 : 0;
}
