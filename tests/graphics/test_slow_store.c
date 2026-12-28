// SPDX-License-Identifier: MIT
/* The shader store on a disk that doesn't answer. Here close(), mkdir() and reading the directory wait until the test
 * lets them go on, as they do on a slow disk. Choosing the store, compiling, dispatching, creating pipelines and
 * storing more than may wait all have to go on meanwhile, without the driver's lock being held and without looking
 * for files that aren't there, and afterwards every file has to be there and whole. A process killed during a write
 * leaves no entry behind. The directory may be missing, vanish, be created by two processes at once, or not be
 * possible at all: shaders work in any case. */
#include <dirent.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <unistd.h>
#include "nir.h"
#include "mfv3d.h"
#include "mfv3d_offline.h"

static struct nir_shader *translate_unlocked(struct mf_device *dev, const void *bitcode, size_t size, const char *name,
                                    const void *constants, const void *linked, unsigned linked_count,
                                    void *varyings, void *info, char *err, size_t err_size);
static bool compile_unlocked(struct mf_device *dev, nir_shader *s, uint32_t tex32, struct mf_compute_pipeline *out,
                    FILE *log);
#include "air2nir.h"
#define mf_air_to_nir_linked(dev, bc, size, name, fc, linked, n, vary, info, err, err_size)                  \
   translate_unlocked(dev, bc, size, name, fc, linked, n, vary, info, err, err_size)
#define mf_compute_compile compile_unlocked
#include "mfcs.c"
#undef mf_compute_compile
#undef mf_air_to_nir_linked

#define CHECK(x)                                                                                             \
   do {                                                                                                      \
      if (!(x)) {                                                                                            \
         fprintf(stderr, "FAIL slow store, line %d: %s\n", __LINE__, #x);                                    \
         _exit(1);                                                                                           \
      }                                                                                                      \
   } while (0)

static struct mf_offline gpu;
static atomic_uint compiles;

/* ---- the disk ---- */
static pthread_mutex_t disk = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t disk_changed = PTHREAD_COND_INITIALIZER;
static bool stuck;
static unsigned closing; /* close(), mkdir() and opendir() calls that wait */
static pthread_t test_thread;

static void disk_wait(void)
{
   pthread_mutex_lock(&disk);
   closing++;
   pthread_cond_broadcast(&disk_changed);
   while (stuck) pthread_cond_wait(&disk_changed, &disk);
   closing--;
   pthread_mutex_unlock(&disk);
}

static char dir[] = "/tmp/malum-slow-store-XXXXXX";
static atomic_uint missed; /* files of the store that were looked for in vain */
int real_open(const char *path, int flags, ...) __asm("_open$NOCANCEL");
int open(const char *path, int flags, ...)
{
   va_list args;
   va_start(args, flags);
   const int mode = flags & O_CREAT ? va_arg(args, int) : 0;
   va_end(args);
   const int fd = real_open(path, flags, mode);
   if (fd < 0 && errno == ENOENT && !strncmp(path, dir, strlen(dir))) missed++;
   return fd;
}

int real_close(int fd) __asm("_close$NOCANCEL");
int close(int fd)
{
   struct stat st;
   /* only files being written: the store's */
   if ((fcntl(fd, F_GETFL) & O_ACCMODE) == O_WRONLY && fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
      CHECK(!pthread_equal(pthread_self(), test_thread));
      disk_wait();
   }
   return real_close(fd);
}

static atomic_uint mkdirs;
static int meet_out = -1, meet_in = -1; /* where the other process that creates the directory is met */
int mkdir(const char *path, mode_t mode)
{
   CHECK(!pthread_equal(pthread_self(), test_thread));
   mkdirs++;
   disk_wait();
   char c = 0;
   if (meet_out >= 0) CHECK(write(meet_out, &c, 1) == 1 && read(meet_in, &c, 1) == 1);
   return mkdirat(AT_FDCWD, path, mode);
}

/* the test itself may look at any time */
DIR *opendir(const char *path)
{
   if (!pthread_equal(pthread_self(), test_thread)) disk_wait();
   const int fd = real_open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
   return fd < 0 ? NULL : fdopendir(fd);
}

static void set_stuck(bool on)
{
   pthread_mutex_lock(&disk);
   stuck = on;
   pthread_cond_broadcast(&disk_changed);
   pthread_mutex_unlock(&disk);
}

static void wait_held(void)
{
   pthread_mutex_lock(&disk);
   while (!closing) pthread_cond_wait(&disk_changed, &disk);
   pthread_mutex_unlock(&disk);
}

/* ---- the compilers, which must not run under the driver's lock ---- */
static void check_unlocked(void)
{
   /* The other thread may have it for a moment. If this one has it, it never comes free. */
   int busy, tries = 0;
   while ((busy = pthread_mutex_trylock(&g_lock)) && ++tries < 10000) usleep(1000);
   CHECK(!busy);
   pthread_mutex_unlock(&g_lock);
}

static struct nir_shader *translate_unlocked(struct mf_device *dev, const void *bitcode, size_t size, const char *name,
                                    const void *constants, const void *linked, unsigned linked_count,
                                    void *varyings, void *info, char *err, size_t err_size)
{
   check_unlocked();
   return mf_air_to_nir_linked(dev, bitcode, size, name, constants, linked, linked_count, varyings, info, err,
                               err_size);
}

static bool compile_unlocked(struct mf_device *dev, nir_shader *s, uint32_t tex32, struct mf_compute_pipeline *out,
                    FILE *log)
{
   check_unlocked();
   compiles++;
   return mf_compute_compile(dev, s, tex32, out, log);
}

/* ---- the driver ---- */
static void *module;
static size_t module_size;
static struct mf_bo *out;

static void count_in(const char *path, unsigned *entries, unsigned *unfinished)
{
   *entries = *unfinished = 0;
   DIR *d = opendir(path);
   CHECK(d);
   for (struct dirent *e; (e = readdir(d));) {
      if (e->d_name[0] == '.') continue;
      if (strstr(e->d_name, ".tmp")) ++*unfinished;
      else ++*entries;
   }
   closedir(d);
}

static void count_files(unsigned *entries, unsigned *unfinished) { count_in(dir, entries, unfinished); }

static void remove_store(const char *path)
{
   DIR *d = opendir(path);
   CHECK(d);
   for (struct dirent *e; (e = readdir(d));)
      if (e->d_name[0] != '.') CHECK(unlinkat(dirfd(d), e->d_name, 0) == 0);
   closedir(d);
   CHECK(rmdir(path) == 0);
}

static struct mf_perf_counters perf(void)
{
   struct mf_perf_counters c;
   mf_perf_take_reset(&c);
   return c;
}

static const char *const kernels[] = { "grid", "group", "nominal", "index" };
/* The store also holds each kernel as it is before it's compiled for one group size. Those aren't counted as stored. */
enum { translated = sizeof(kernels) / sizeof(kernels[0]) };

/* Every kernel in groups of three sizes. */
static void dispatch_all(void)
{
   for (unsigned k = 0; k < translated; ++k) {
      char err[512] = "";
      struct mfcs_pipeline *p =
         mfcs_pipeline_create(module, module_size, kernels[k], NULL, err, sizeof(err));
      if (!p) fprintf(stderr, "%s\n", err);
      CHECK(p);
      for (uint32_t side = 2; side <= 8; side *= 2) {
         struct mfcs_bindings b = { .buffers[0] = { .handle = out->handle, .va = out->offset, .size = out->size } };
         const uint32_t groups[3] = { 2, 2, 1 }, tg[3] = { side, side, 1 };
         const bool ok = mfcs_dispatch(p, &b, groups, tg, NULL, err, sizeof(err));
         if (!ok) fprintf(stderr, "%s\n", err);
         CHECK(ok);
         check_unlocked();
      }
      mfcs_pipeline_destroy(p);
   }
}

static void *dispatch_thread(void *arg)
{
   (void)arg;
   dispatch_all();
   return NULL;
}

static void *let_go(void *arg)
{
   (void)arg;
   usleep(200000);
   set_stuck(false);
   return NULL;
}

/* A second process is killed while it writes its first file. */
static void check_kill(const char *self)
{
   unsigned entries, unfinished;
   const pid_t child = fork();
   CHECK(child >= 0);
   if (!child) {
      execl(self, self, dir, (char *)NULL);
      _exit(3);
   }
   int status = 0;
   CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
   count_files(&entries, &unfinished);
   CHECK(!entries && unfinished == 1);
}

/* a fresh cache for the store at path */
static void start_over(const char *path)
{
   mf_shader_cache_free(&g_dev);
   perf();
   mkdirs = missed = 0;
   CHECK(mfcs_set_shader_cache_dir(path));
}

/* The directory isn't there at first. */
static void check_missing(const char *path, unsigned built)
{
   unsigned entries, unfinished;
   struct stat st;
   start_over(path);
   mf_shader_cache_flush(&g_dev);
   CHECK(lstat(path, &st) != 0 && !mkdirs); /* only when there is something to store */
   set_stuck(true);
   dispatch_all();
   wait_held(); /* in mkdir() */
   dispatch_all();
   struct mf_perf_counters c = perf();
   CHECK(c.builds == built && !c.stored && mkdirs == 1 && lstat(path, &st) != 0);
   set_stuck(false);
   mf_shader_cache_flush(&g_dev);
   count_in(path, &entries, &unfinished);
   CHECK(entries == built + translated && !unfinished && mkdirs == 1 && !missed && perf().stored == built);
   CHECK(lstat(path, &st) == 0 && (st.st_mode & 0777) == 0700);
}

/* It vanishes while the store at path is in use, and is there again with the next entry. */
static void check_removed(const char *path)
{
   unsigned entries, unfinished;
   uint8_t before[32] = { 0, 2 }, after[32] = { 0, 3 };
   size_t n = 0;
   mf_air_cache_write(&g_dev, before, "before", 6);
   mf_shader_cache_flush(&g_dev);
   remove_store(path);
   missed = mkdirs = 0;
   CHECK(!mf_air_cache_read(&g_dev, before, &n));
   dispatch_all();
   mf_air_cache_write(&g_dev, after, "after", 5);
   mf_shader_cache_flush(&g_dev);
   count_in(path, &entries, &unfinished);
   CHECK(entries == 1 + translated && !unfinished && mkdirs == 1);
   void *back = mf_air_cache_read(&g_dev, after, &n);
   CHECK(back && n == 5 && !memcmp(back, "after", 5));
   free(back);
   CHECK(!mf_air_cache_read(&g_dev, before, &n) && !missed); /* it isn't looked for any more */
   remove_store(path);
}

/* It can't be created, or it isn't private: shaders are built and used, nothing is stored and nothing tried again. */
static void check_unusable(const char *path, unsigned tries, unsigned built)
{
   start_over(path);
   dispatch_all();
   mf_shader_cache_flush(&g_dev);
   CHECK(mkdirs == tries);
   uint8_t digest[32] = { 0, 4 };
   size_t n = 0;
   for (unsigned i = 0; i < 100; ++i) {
      digest[2] = i;
      mf_air_cache_write(&g_dev, digest, "no", 2);
   }
   mf_shader_cache_flush(&g_dev);
   dispatch_all();
   const struct mf_perf_counters c = perf();
   CHECK(c.builds == built && !c.stored && !c.disk_hits && mkdirs == tries);
   CHECK(!mf_air_cache_read(&g_dev, digest, &n));
}

/* Two processes find it missing, and only then does either create it. */
static void check_two(const char *self, const char *path, unsigned built)
{
   int ready[2], go[2];
   char in[16], out_[16], both[2];
   pid_t child[2];
   CHECK(pipe(ready) == 0 && pipe(go) == 0);
   snprintf(out_, sizeof(out_), "%d", ready[1]);
   snprintf(in, sizeof(in), "%d", go[0]);
   for (unsigned i = 0; i < 2; ++i) {
      child[i] = fork();
      CHECK(child[i] >= 0);
      if (!child[i]) {
         execl(self, self, path, out_, in, (char *)NULL);
         _exit(3);
      }
   }
   for (unsigned i = 0; i < 2; ++i) CHECK(read(ready[0], &both[i], 1) == 1);
   CHECK(write(go[1], both, 2) == 2);
   for (unsigned i = 0; i < 2; ++i) {
      int status = 0;
      CHECK(waitpid(child[i], &status, 0) == child[i] && WIFEXITED(status) && !WEXITSTATUS(status));
   }
   unsigned entries, unfinished;
   count_in(path, &entries, &unfinished);
   CHECK(entries == built + translated && !unfinished);
   for (unsigned i = 0; i < 2; ++i) close(ready[i]), close(go[i]);
   remove_store(path);
}

int main(int argc, char **argv)
{
   alarm(120); /* whatever waits for the disk here would wait forever */
   test_thread = pthread_self();
   mf_offline_init(&gpu);
   CHECK(mfcs_init_backend(&mf_offline_ops, &gpu));
   FILE *f = fopen("grid_size.bc", "rb");
   CHECK(f);
   module = malloc(1 << 16);
   module_size = fread(module, 1, 1 << 16, f);
   fclose(f);
   out = mf_bo_create(&g_dev, 64 * 64 * 4 * 16, "out");
   if (argc > 3) { /* one of the two that create the directory */
      meet_out = atoi(argv[2]);
      meet_in = atoi(argv[3]);
      CHECK(mfcs_set_shader_cache_dir(argv[1]));
      dispatch_all();
      mf_shader_cache_flush(&g_dev);
      const struct mf_perf_counters c = perf();
      CHECK(c.builds && c.stored == c.builds && mkdirs == 1);
      return 0;
   }
   if (argc > 1) { /* the process that is killed */
      CHECK(mfcs_set_shader_cache_dir(argv[1]));
      mf_shader_cache_flush(&g_dev); /* the directory has been read: what gets stuck is a file */
      set_stuck(true);
      dispatch_all();
      wait_held();
      kill(getpid(), SIGKILL);
   }
   CHECK(mkdtemp(dir));
   check_kill(argv[0]);

   /* all of it while the first file is stuck, from two threads */
   unsigned entries, unfinished;
   CHECK(mfcs_set_shader_cache_dir(dir));
   mf_shader_cache_flush(&g_dev);
   set_stuck(true);
   perf();
   dispatch_all();
   wait_held();
   pthread_t other;
   CHECK(pthread_create(&other, NULL, dispatch_thread, NULL) == 0);
   dispatch_all();
   CHECK(pthread_join(other, NULL) == 0);
   struct mf_perf_counters c = perf();
   const unsigned built = c.builds;
   CHECK(built >= 4 && !c.stored && c.mem_hits && !c.disk_hits);
   CHECK(c.builds + c.mem_hits == compiles);
   count_files(&entries, &unfinished);
   CHECK(!entries && unfinished == 2); /* the killed one's and this one */
   CHECK(!missed);

   /* then all of it arrives */
   set_stuck(false);
   mf_shader_cache_flush(&g_dev);
   count_files(&entries, &unfinished);
   CHECK(entries == built + translated && unfinished == 1 && perf().stored == built);

   /* what this process stored it finds again */
   uint8_t digest[32] = { 0, 1 };
   size_t length = 0;
   CHECK(!mf_air_cache_read(&g_dev, digest, &length));
   mf_air_cache_write(&g_dev, digest, "stored", 6);
   mf_shader_cache_flush(&g_dev);
   void *again = mf_air_cache_read(&g_dev, digest, &length);
   CHECK(again && length == 6 && !memcmp(again, "stored", 6) && !missed);
   free(again);
   digest[1] = 0;

   /* a fresh cache finds everything there, even before the directory has been read */
   set_stuck(true);
   start_over(dir);
   wait_held(); /* in opendir() */
   dispatch_all();
   c = perf();
   CHECK(!c.builds && c.disk_hits == built);
   set_stuck(false);
   start_over(dir);
   mf_shader_cache_flush(&g_dev);
   dispatch_all();
   c = perf();
   CHECK(!c.builds && c.disk_hits == built && !missed && !mkdirs);

   char path[sizeof(dir) + 16];
   snprintf(path, sizeof(path), "%s/store", dir);
   check_missing(path, built);
   check_removed(path);
   check_two(argv[0], path, built);
   snprintf(path, sizeof(path), "%s/none/store", dir);
   check_unusable(path, 1, built);
   CHECK(chmod(dir, 0755) == 0);
   check_unusable(dir, 0, built);
   CHECK(chmod(dir, 0700) == 0);
   start_over(dir);

   /* more than may wait is dropped, not waited for: 16 MiB of 4 MiB each */
   const size_t big = 4u << 20;
   uint8_t *data = malloc(big);
   memset(data, 0x5a, big);
   set_stuck(true);
   for (digest[0] = 0; digest[0] < 12; ++digest[0]) mf_air_cache_write(&g_dev, digest, data, big);
   wait_held();
   check_unlocked();
   /* freeing the cache writes what is waiting */
   CHECK(pthread_create(&other, NULL, let_go, NULL) == 0);
   mf_shader_cache_free(&g_dev);
   CHECK(pthread_join(other, NULL) == 0);
   CHECK(mfcs_set_shader_cache_dir(dir));
   for (digest[0] = 0; digest[0] < 12; ++digest[0]) {
      size_t n = 0;
      uint8_t *back = mf_air_cache_read(&g_dev, digest, &n);
      CHECK((back != NULL) == (digest[0] < 4));
      CHECK(!back || (n == big && !memcmp(back, data, big)));
      free(back);
   }
   free(data);
   free(module);
   mf_bo_destroy(&g_dev, out);
   printf("PASS slow store: %u shaders built and used while the disk stands still, all stored afterwards\n", built);
   return 0;
}
