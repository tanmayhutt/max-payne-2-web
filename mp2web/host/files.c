// Files and registry as the game sees them.
//
// The game lives at C:\MP2\. Reads of C:\MP2\x look in userdata/MP2/x first, then in gamedata/x (the untouched
// game folder). Every write goes under userdata/, so the game data is never modified. Paths outside C:\MP2\
// (saves in My Documents, temp files) live under userdata/<drive>/... . In the browser the same two roots become
// the game/ and save/ folders of the page's private storage.
#define _GNU_SOURCE
#include "win32.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <fcntl.h>
#include <unistd.h>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

#define GAME_DIR "C:\\MP2"
#define INVALID 0xFFFFFFFFu
#define MAXF 256
#define HFILE0 0x00000400u
#define HFIND0 0x00010000u
#define HMAP0 0x00020000u

#ifdef __EMSCRIPTEN__
static const char *root_game = "/opfs/game", *root_user = "/opfs/save"; // browser storage (OPFS), as maxpayne.cc names them
#else
static const char *root_game = "gamedata", *root_user = "userdata";
#endif

// ---- paths ------------------------------------------------------------------------------------------
// Guest path -> absolute Windows path with backslashes, "." and ".." resolved.
static char cur_dir[600] = GAME_DIR; // the current directory, a full guest path
static void win_full(const char *in, char *out, size_t cap) {
  char tmp[1024];
  if (isalpha((unsigned char)in[0]) && in[1] == ':') snprintf(tmp, sizeof tmp, "%s", in);
  else if (in[0] == '\\' || in[0] == '/') snprintf(tmp, sizeof tmp, "C:%s", in);
  else snprintf(tmp, sizeof tmp, "%s\\%s", cur_dir, in);
  char *parts[128];
  int n = 0;
  for (char *q = tmp + 2; *q;) {
    while (*q == '\\' || *q == '/') *q++ = 0;
    if (!*q) break;
    char *s = q;
    while (*q && *q != '\\' && *q != '/') q++;
    char save = *q;
    *q = 0;
    if (!strcmp(s, "..")) { if (n) n--; }
    else if (strcmp(s, ".") && n < 128) parts[n++] = s;
    *q = save;
    if (save) *q++ = 0;
  }
  size_t o = (size_t)snprintf(out, cap, "%c:", toupper((unsigned char)tmp[0]));
  if (!n) snprintf(out + o, cap - o, "\\");
  for (int i = 0; i < n && o < cap; i++) o += (size_t)snprintf(out + o, cap - o, "\\%s", parts[i]);
}

#ifdef __EMSCRIPTEN__
// ---- game files still on the server ------------------------------------------------------------------------
// The page starts the game before the large data files are in browser storage. Until one of them is, the game
// reads it from the server piece by piece (HTTP ranges), exactly the bytes it asks for. game/.remote lists those
// files: size, name in lower case, address. Once the page has saved a file, the stored copy is used instead.
#define RBLOCK (1u << 18) // 256 KB: a small read far away costs little; reading on grows the request to 2 MB
#define RBLOCKS 256
#define RRUN 8
typedef struct Remote { char name[260], url[700]; uint64_t size; uint32_t last, run; } Remote;
typedef struct RFile { FILE *f; Remote *r; uint64_t pos; } RFile;
typedef struct RBlk { Remote *r; uint32_t idx, len, age; uint8_t *data; } RBlk;
static Remote *remotes;
static int remote_n;
static RFile rfiles[64];
static RBlk rblks[RBLOCKS];
static uint32_t rclock;
static _Atomic int remote_busy, remote_reads;
static _Atomic unsigned remote_kb;
// For the page: 1 while the game waits for a piece of a file, plus a count of such reads. The page holds its own
// background download back meanwhile, so the game gets the connection.
EMSCRIPTEN_KEEPALIVE int mp2_remote_busy(void) { return remote_busy; }
EMSCRIPTEN_KEEPALIVE int mp2_remote_reads(void) { return remote_reads; }
EMSCRIPTEN_KEEPALIVE unsigned mp2_remote_kb(void) { return remote_kb; } // how much the game has read from the server

EM_JS(int, remote_fetch, (const char *url, double off, int len, uint8_t *dst), {
  try {
    var x = new XMLHttpRequest();
    x.open('GET', UTF8ToString(url >>> 0), false);
    x.responseType = 'arraybuffer';
    x.setRequestHeader('Range', 'bytes=' + off + '-' + (off + len - 1));
    x.send();
    if (x.status !== 206 && x.status !== 200) return -1;
    var b = new Uint8Array(x.response);
    if (x.status === 200) b = b.subarray(off, off + len); // a server without ranges sent the whole file
    if (b.length > len) b = b.subarray(0, len);
    HEAPU8.set(b, dst >>> 0);
    return b.length;
  } catch (e) { return -1; }
});

static void remote_load(void) {
  char path[1100], line[1200];
  snprintf(path, sizeof path, "%s/.remote", root_game);
  FILE *f = fopen(path, "r");
  if (!f) return;
  while (fgets(line, sizeof line, f)) {
    char *t1 = strchr(line, '\t'), *t2 = t1 ? strchr(t1 + 1, '\t') : 0;
    if (!t2) continue;
    *t1 = *t2 = 0;
    t2[strcspn(t2 + 1, "\r\n") + 1] = 0;
    remotes = realloc(remotes, (size_t)(remote_n + 1) * sizeof *remotes);
    Remote *r = &remotes[remote_n++];
    memset(r, 0, sizeof *r);
    r->size = strtoull(line, 0, 10);
    snprintf(r->name, sizeof r->name, "%s", t1 + 1);
    snprintf(r->url, sizeof r->url, "%s", t2 + 1);
    r->last = 0xFFFFFFFFu;
  }
  fclose(f);
  if (remote_n) fprintf(stderr, "files: %d large game files are read from the server until the browser has saved them\n", remote_n);
}
static Remote *remote_find(const char *game_path) { // a host path under the game root
  size_t rl = strlen(root_game);
  if (!remote_n || strncmp(game_path, root_game, rl) || game_path[rl] != '/') return 0;
  for (int i = 0; i < remote_n; i++) if (!strcasecmp(remotes[i].name, game_path + rl + 1)) return &remotes[i];
  return 0;
}
// 1 while a listed file is not whole in browser storage. The page creates the stored file empty and fills it in
// when its download ends, so a stored file of another size is not ready yet.
static int remote_pending(const char *game_path) {
  Remote *r = remote_find(game_path);
  struct stat st;
  return r && (stat(game_path, &st) || (uint64_t)st.st_size != r->size);
}
static RBlk *rblk_slot(void) {
  RBlk *v = &rblks[0];
  for (int i = 0; i < RBLOCKS; i++) { if (!rblks[i].r) return &rblks[i]; if (rblks[i].age < v->age) v = &rblks[i]; }
  return v;
}
static RBlk *rblk_get(Remote *r, uint32_t idx) {
  for (int i = 0; i < RBLOCKS; i++) if (rblks[i].r == r && rblks[i].idx == idx) { rblks[i].age = ++rclock; return &rblks[i]; }
  // Reading on from the last piece: ask for more at once, up to 2 MB. A jump elsewhere starts small again.
  r->run = (r->last != 0xFFFFFFFFu && idx == r->last + 1) ? (r->run < RRUN ? r->run * 2 : RRUN) : 1;
  if (!r->run) r->run = 1;
  uint32_t total = (uint32_t)((r->size + RBLOCK - 1) / RBLOCK), n = r->run;
  if (idx >= total) return 0;
  if (idx + n > total) n = total - idx;
  for (uint32_t k = 1; k < n; k++) // stop before a piece that is already here
    for (int i = 0; i < RBLOCKS; i++) if (rblks[i].r == r && rblks[i].idx == idx + k) { n = k; break; }
  uint64_t off = (uint64_t)idx * RBLOCK, want = (uint64_t)n * RBLOCK;
  if (off + want > r->size) want = r->size - off;
  uint8_t *tmp = malloc((size_t)want ? (size_t)want : 1);
  int got = -1;
  remote_reads++;
  remote_busy = 1;
  for (int tries = 0; tries < 6 && got < 0; tries++) {
    if (tries) usleep(400000u * (unsigned)tries);
    got = remote_fetch(r->url, (double)off, (int)want, tmp);
  }
  remote_busy = 0;
  if (got > 0) remote_kb += (unsigned)got / 1024;
  if (got < 0) { fprintf(stderr, "files: cannot read %s from the server (offset %llu)\n", r->name, (unsigned long long)off); free(tmp); return 0; }
  RBlk *first = 0;
  for (uint32_t k = 0; k < n && (uint64_t)k * RBLOCK < (uint64_t)got; k++) {
    RBlk *b = rblk_slot();
    if (!b->data) b->data = malloc(RBLOCK);
    b->r = r; b->idx = idx + k; b->age = ++rclock;
    b->len = (uint32_t)((uint64_t)got - (uint64_t)k * RBLOCK < RBLOCK ? (uint64_t)got - (uint64_t)k * RBLOCK : RBLOCK);
    memcpy(b->data, tmp + (size_t)k * RBLOCK, b->len);
    if (!k) first = b;
  }
  free(tmp);
  r->last = idx + n - 1;
  if (first) first->age = ++rclock;
  return first;
}
static ssize_t rf_read(void *cookie, char *buf, size_t n) {
  RFile *rf = cookie;
  size_t done = 0;
  while (done < n && rf->pos < rf->r->size) {
    RBlk *b = rblk_get(rf->r, (uint32_t)(rf->pos / RBLOCK));
    uint32_t in = (uint32_t)(rf->pos % RBLOCK);
    if (!b || in >= b->len) break;
    size_t take = b->len - in;
    if (take > n - done) take = n - done;
    memcpy(buf + done, b->data + in, take);
    done += take; rf->pos += take;
  }
  return (ssize_t)done;
}
static int rf_seek(void *cookie, off_t *off, int whence) {
  RFile *rf = cookie;
  int64_t to = whence == SEEK_SET ? *off : whence == SEEK_CUR ? (int64_t)rf->pos + *off : (int64_t)rf->r->size + *off;
  if (to < 0) return -1;
  rf->pos = (uint64_t)to;
  *off = (off_t)to;
  return 0;
}
static int rf_close(void *cookie) { RFile *rf = cookie; rf->f = 0; rf->r = 0; return 0; }
static FILE *remote_open(const char *game_path) {
  Remote *r = remote_find(game_path);
  if (!r) return 0;
  for (int i = 0; i < 64; i++)
    if (!rfiles[i].r) {
      rfiles[i].r = r; rfiles[i].pos = 0;
      cookie_io_functions_t io = {rf_read, 0, rf_seek, rf_close};
      rfiles[i].f = fopencookie(&rfiles[i], "rb", io);
      if (!rfiles[i].f) rfiles[i].r = 0;
      return rfiles[i].f;
    }
  return 0;
}
static int remote_stat(FILE *f, struct stat *st) { // 1 if f is a file read from the server
  for (int i = 0; i < 64; i++)
    if (rfiles[i].r && rfiles[i].f == f) { memset(st, 0, sizeof *st); st->st_mode = S_IFREG | 0444; st->st_size = (off_t)rfiles[i].r->size; st->st_mtime = 1066000000; return 1; }
  return 0;
}
#endif
// ---- files the game opens again and again ---------------------------------------------------------------------
// The game reopens some files thousands of times: the save on the main menu, the archive for each asset. Opening a
// file in browser storage is a slow call, so a file opened for reading stays open, and each handle on it reads it
// with its own position. Lookups of paths are remembered too. Any change to the files forgets what it touches.
typedef struct Shared { char path[1100]; int fd, refs, stale; struct stat st; } Shared;
typedef struct SFile { FILE *f; Shared *s; uint64_t pos; } SFile;
static Shared shared[32];
static SFile sfiles[MAXF];
static int shared_next;
static void shared_drop(Shared *s) { close(s->fd); s->fd = -1; s->path[0] = 0; s->stale = 0; s->refs = 0; }
static void shared_size(Shared *s, struct stat *st) { // a file written since it was opened: ask again
  *st = s->st;
  if (s->stale) fstat(s->fd, st);
}
static ssize_t sf_read(void *cookie, char *buf, size_t n) {
  SFile *sf = cookie;
  ssize_t got = pread(sf->s->fd, buf, n, (off_t)sf->pos);
  if (got > 0) sf->pos += (uint64_t)got;
  return got < 0 ? -1 : got;
}
static int sf_seek(void *cookie, off_t *off, int whence) {
  SFile *sf = cookie;
  struct stat st;
  if (whence == SEEK_END) shared_size(sf->s, &st);
  int64_t to = whence == SEEK_SET ? *off : whence == SEEK_CUR ? (int64_t)sf->pos + *off : (int64_t)st.st_size + *off;
  if (to < 0) return -1;
  sf->pos = (uint64_t)to;
  *off = (off_t)to;
  return 0;
}
static int sf_close(void *cookie) {
  SFile *sf = cookie;
  Shared *s = sf->s;
  sf->f = 0; sf->s = 0;
  if (--s->refs <= 0 && s->stale) shared_drop(s);
  return 0;
}
#ifdef __APPLE__
static int sf_read_a(void *c, char *b, int n) { return (int)sf_read(c, b, (size_t)n); }
static fpos_t sf_seek_a(void *c, fpos_t o, int w) { off_t x = (off_t)o; return sf_seek(c, &x, w) ? -1 : (fpos_t)x; }
#endif
static FILE *shared_open(const char *path) {
  Shared *s = 0;
  for (int i = 0; i < 32 && !s; i++) if (shared[i].path[0] && !shared[i].stale && !strcmp(shared[i].path, path)) s = &shared[i];
  if (!s) {
    for (int k = 0; k < 32 && !s; k++) { // a free slot, else the next one no handle uses
      Shared *t = &shared[(shared_next + k) % 32];
      if (!t->path[0] || !t->refs) { s = t; shared_next = (shared_next + k + 1) % 32; }
    }
    if (!s) return fopen(path, "rb");
    if (s->path[0]) shared_drop(s);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    if (fstat(fd, &s->st)) { close(fd); return 0; }
    snprintf(s->path, sizeof s->path, "%s", path);
    s->fd = fd; s->refs = 0; s->stale = 0;
  }
  for (int i = 0; i < MAXF; i++)
    if (!sfiles[i].s) {
      FILE *f;
#ifdef __APPLE__
      f = funopen(&sfiles[i], sf_read_a, 0, sf_seek_a, sf_close);
#else
      cookie_io_functions_t io = {sf_read, 0, sf_seek, sf_close};
      f = fopencookie(&sfiles[i], "rb", io);
#endif
      if (!f) return 0;
      sfiles[i].f = f; sfiles[i].s = s; sfiles[i].pos = 0;
      s->refs++;
      return f;
    }
  return fopen(path, "rb");
}
static int shared_stat(FILE *f, struct stat *st) {
  for (int i = 0; i < MAXF; i++) if (sfiles[i].s && sfiles[i].f == f) { shared_size(sfiles[i].s, st); return 1; }
  return 0;
}
static void shared_written(const char *path) { // path 0: every file
  for (int i = 0; i < 32; i++)
    if (shared[i].path[0] && (!path || !strcmp(shared[i].path, path))) {
      if (shared[i].refs) shared[i].stale = 1;
      else shared_drop(&shared[i]);
    }
}
static unsigned known_gen = 1;
static void fs_changed(const char *path) { known_gen++; shared_written(path); }

static int handle_stat(FILE *f, struct stat *st) {
#ifdef __EMSCRIPTEN__
  if (remote_stat(f, st)) return 0;
#endif
  if (shared_stat(f, st)) return 0;
  return fstat(fileno(f), st);
}

// Host paths for a guest path: where a write goes (always under userdata) and, for game files, the read-only original.
static void host_paths(const char *guest, char *user, char *game, size_t cap) {
  char full[1024];
  win_full(guest, full, sizeof full);
  for (char *q = full; *q; q++) if (*q == '\\') *q = '/';
  size_t gl = strlen(GAME_DIR);
  game[0] = 0;
  if (!strncasecmp(full, "C:/MP2", gl) && (full[gl] == '/' || !full[gl])) {
    snprintf(user, cap, "%s/MP2%s", root_user, full + gl);
    snprintf(game, cap, "%s%s", root_game, full + gl);
  } else {
    snprintf(user, cap, "%s/%c%s", root_user, full[0], full + 2);
  }
#ifdef __EMSCRIPTEN__ // browser storage tells upper from lower case, Windows does not: everything is stored in lower case
  for (char *q = user + strlen(root_user); *q; q++) *q = (char)tolower((unsigned char)*q);
  for (char *q = game[0] ? game + strlen(root_game) : game; *q; q++) *q = (char)tolower((unsigned char)*q);
#endif
}
// The existing file or folder a guest path names, or 0.
typedef struct Known { unsigned gen; int found; char key[1100], path[1100]; struct stat st; } Known;
static Known known[256];
static int existing_remote; // the last host_existing answer is a file still on the server
static const char *host_existing(const char *guest, char *buf, size_t cap, struct stat *st) {
  char user[1100], game[1100];
  host_paths(guest, user, game, sizeof user);
  existing_remote = 0;
  unsigned h = 5381;
  for (const char *q = user; *q; q++) h = h * 33 + (unsigned char)*q;
  Known *k = &known[h % 256];
  if (k->gen == known_gen && !strcmp(k->key, user)) {
    if (!k->found) return 0;
    *st = k->st; snprintf(buf, cap, "%s", k->path); return buf;
  }
  const char *at = 0;
  if (!stat(user, st)) at = user;
#ifdef __EMSCRIPTEN__
  Remote *r = !at && game[0] && remote_pending(game) ? remote_find(game) : 0; // not whole in the browser yet: read from the server
  if (r) { // not remembered: the stored copy is used once the page has saved it
    memset(st, 0, sizeof *st); st->st_mode = S_IFREG | 0444; st->st_size = (off_t)r->size; st->st_mtime = 1066000000;
    existing_remote = 1;
    snprintf(buf, cap, "%s", game);
    return buf;
  }
#endif
  if (!at && game[0] && !stat(game, st)) at = game;
  k->gen = known_gen; k->found = at != 0;
  snprintf(k->key, sizeof k->key, "%s", user);
  if (!at) return 0;
  snprintf(k->path, sizeof k->path, "%s", at);
  k->st = *st;
  snprintf(buf, cap, "%s", at);
  return buf;
}
static void mkdirs_for(const char *path) {
  char tmp[1100];
  snprintf(tmp, sizeof tmp, "%s", path);
  for (char *q = tmp + 1; *q; q++)
    if (*q == '/') { *q = 0; mkdir(tmp, 0755); *q = '/'; }
}
static uint64_t filetime(time_t t) { return ((uint64_t)t + 11644473600ull) * 10000000ull; }

// ---- open files -------------------------------------------------------------------------------------
static FILE *files[MAXF];
static char *wpaths[MAXF]; // where a handle open for writing writes
static void handle_wrote(uint32_t h) { // a write changes the file's size: forget what was known of it
  uint32_t i = (h - HFILE0) / 4;
  if (h < HFILE0 || i >= MAXF || !wpaths[i]) return;
  for (int k = 0; k < 256; k++) if (known[k].gen == known_gen && (!strcmp(known[k].key, wpaths[i]) || !strcmp(known[k].path, wpaths[i]))) known[k].gen = 0;
  shared_written(wpaths[i]);
}
static FILE *file_of(uint32_t h) {
  uint32_t i = (h - HFILE0) / 4;
  return (h >= HFILE0 && i < MAXF) ? files[i] : 0;
}

static void k_CreateFileA(Cpu *c) { // (name, access, share, security, disposition, flags, template)
  const char *name = P(ARG(0));
  uint32_t access = ARG(1), disp = ARG(4);
  char user[1100], game[1100], ex[1100];
  struct stat st;
  host_paths(name, user, game, sizeof user);
  const char *have = host_existing(name, ex, sizeof ex, &st);
  int writes = (access & 0x40000000u) != 0 || disp == 1 || disp == 2 || disp == 5;
  FILE *f = 0;
  if (getenv("MP2_FILELOG")) {
    fprintf(stderr, "file: open \"%s\" access %x disp %u from", name, access, disp);
    fprintf(stderr, " %x |", r32(c->esp));
    for (uint32_t bp = c->ebp, n = 0; bp > c->esp && bp - c->esp < 0x100000 && n < 14; bp = r32(bp), n++) fprintf(stderr, " %x", r32(bp + 4));
    fprintf(stderr, "\n");
  }
  if (have && S_ISDIR(st.st_mode)) { last_error = 5; RET(7, INVALID); }
  if (!writes) {
    if (!have || disp != 3) { if (rt_trace) fprintf(stderr, "  open \"%s\": not found\n", name); last_error = 2; RET(7, INVALID); }
#ifdef __EMSCRIPTEN__
    f = existing_remote ? remote_open(have) : shared_open(have);
#else
    f = shared_open(have);
#endif
  } else {
    if (disp == 1 && have) { last_error = 80; RET(7, INVALID); }
    if ((disp == 3 || disp == 5) && !have) { last_error = 2; RET(7, INVALID); }
    fs_changed(user);
    mkdirs_for(user);
    if (have && strcmp(have, user) && (disp == 3 || disp == 4)) { // first write to a game file: work on a private copy
      FILE *src = fopen(have, "rb"), *dst = fopen(user, "wb");
      char buf[65536];
      size_t n;
      while (src && dst && (n = fread(buf, 1, sizeof buf, src)) > 0) fwrite(buf, 1, n, dst);
      if (src) fclose(src);
      if (dst) fclose(dst);
    }
    struct stat us;
    int exists = !stat(user, &us);
    f = fopen(user, (disp == 2 || disp == 5 || !exists) ? "w+b" : "r+b");
  }
  if (!f) { last_error = 5; RET(7, INVALID); }
  for (uint32_t i = 0; i < MAXF; i++)
    if (!files[i]) {
      files[i] = f;
      free(wpaths[i]); wpaths[i] = writes ? strdup(user) : 0;
      if (rt_trace) fprintf(stderr, "  open \"%s\" %s -> %x\n", name, writes ? "rw" : "r", HFILE0 + 4 * i);
      last_error = 0;
      RET(7, HFILE0 + 4 * i);
    }
  fclose(f);
  last_error = 4;
  RET(7, INVALID);
}
static void k_ReadFile(Cpu *c) { // (handle, buffer, count, &read, overlapped)
  FILE *f = file_of(ARG(0));
  if (!f) { if (ARG(3)) w32(ARG(3), 0); last_error = 6; RET(5, 0); }
  size_t n = fread(P(ARG(1)), 1, ARG(2), f);
  if (ARG(3)) w32(ARG(3), (uint32_t)n);
  RET(5, 1);
}
static void k_WriteFile(Cpu *c) {
  FILE *f = file_of(ARG(0));
  if (!f) { // no console: text written to the standard handles goes to the log
    if (ARG(0) < HFILE0) fwrite(P(ARG(1)), 1, ARG(2), stderr);
    if (ARG(3)) w32(ARG(3), ARG(2));
    RET(5, 1);
  }
  size_t n = fwrite(P(ARG(1)), 1, ARG(2), f);
  handle_wrote(ARG(0));
  if (ARG(3)) w32(ARG(3), (uint32_t)n);
  RET(5, 1);
}
static void k_SetFilePointer(Cpu *c) { // (handle, low, &high, method)
  FILE *f = file_of(ARG(0));
  if (!f) { last_error = 6; RET(4, INVALID); }
  int64_t off = (int32_t)ARG(1);
  if (ARG(2)) off = (int64_t)(((uint64_t)r32(ARG(2)) << 32) | ARG(1));
  fseeko(f, off, ARG(3) == 0 ? SEEK_SET : ARG(3) == 1 ? SEEK_CUR : SEEK_END);
  off_t pos = ftello(f);
  if (ARG(2)) w32(ARG(2), (uint32_t)((uint64_t)pos >> 32));
  last_error = 0;
  RET(4, (uint32_t)pos);
}
static uint64_t size_of(FILE *f) {
  off_t at = ftello(f);
  fseeko(f, 0, SEEK_END);
  off_t n = ftello(f);
  fseeko(f, at, SEEK_SET);
  return (uint64_t)n;
}
static void k_GetFileSize(Cpu *c) {
  FILE *f = file_of(ARG(0));
  if (!f) { last_error = 6; RET(2, INVALID); }
  uint64_t n = size_of(f);
  if (ARG(1)) w32(ARG(1), (uint32_t)(n >> 32));
  RET(2, (uint32_t)n);
}
static void k_SetEndOfFile(Cpu *c) {
  FILE *f = file_of(ARG(0));
  if (f) { fflush(f); if (ftruncate(fileno(f), ftello(f))) {} handle_wrote(ARG(0)); }
  RET(1, f != 0);
}
static void k_FlushFileBuffers(Cpu *c) { FILE *f = file_of(ARG(0)); if (f) fflush(f); RET(1, 1); }
static void k_GetFileType(Cpu *c) { RET(1, file_of(ARG(0)) ? 1 : 0); }
static void k_GetFileTime(Cpu *c) {
  FILE *f = file_of(ARG(0));
  struct stat st;
  if (!f || handle_stat(f, &st)) RET(4, 0);
  for (int i = 1; i <= 3; i++) if (ARG(i)) w64(ARG(i), filetime(st.st_mtime));
  RET(4, 1);
}
static void k_GetFileInformationByHandle(Cpu *c) {
  FILE *f = file_of(ARG(0));
  struct stat st;
  uint32_t o = ARG(1);
  if (!f || handle_stat(f, &st)) RET(2, 0);
  memset(P(o), 0, 52);
  w32(o, 0x20); w64(o + 4, filetime(st.st_mtime)); w64(o + 12, filetime(st.st_mtime)); w64(o + 20, filetime(st.st_mtime));
  w32(o + 28, 0x12345678); w32(o + 32, (uint32_t)((uint64_t)st.st_size >> 32)); w32(o + 36, (uint32_t)st.st_size); w32(o + 40, 1);
  RET(2, 1);
}

// ---- file mappings: a view is a private copy of the file's bytes ------------------------------------------
static uint32_t map_file[64];
static void k_CreateFileMappingA(Cpu *c) { // (file, security, protect, sizeHigh, sizeLow, name)
  if (!file_of(ARG(0))) RET(6, 0);
  for (uint32_t i = 0; i < 64; i++)
    if (!map_file[i]) { map_file[i] = ARG(0); RET(6, HMAP0 + 4 * i); }
  RET(6, 0);
}
static void k_MapViewOfFile(Cpu *c) { // (mapping, access, offsetHigh, offsetLow, bytes)
  uint32_t i = (ARG(0) - HMAP0) / 4;
  FILE *f = (ARG(0) >= HMAP0 && i < 64) ? file_of(map_file[i]) : 0;
  if (!f) RET(5, 0);
  uint64_t size = size_of(f), off = ((uint64_t)ARG(2) << 32) | ARG(3);
  uint32_t n = ARG(4) ? ARG(4) : (uint32_t)(size - off);
  uint32_t p = g_alloc(n ? n : 1, 0);
  off_t at = ftello(f);
  fseeko(f, (off_t)off, SEEK_SET);
  if (fread(P(p), 1, n, f) != n) {}
  fseeko(f, at, SEEK_SET);
  RET(5, p);
}
static void k_UnmapViewOfFile(Cpu *c) { g_free(ARG(0)); RET(1, 1); }

// ---- directory listings ---------------------------------------------------------------------------------
typedef struct Find { int used, n, at; char (*names)[260]; char dir[1024]; } Find;
static Find finds[64];

static int wild(const char *pat, const char *s) { // Windows wildcards, case-insensitive
  if (!*pat) return !*s;
  if (*pat == '*') {
    for (;; s++) { if (wild(pat + 1, s)) return 1; if (!*s) return 0; }
  }
  if (!*s) return 0;
  if (*pat != '?' && tolower((unsigned char)*pat) != tolower((unsigned char)*s)) return 0;
  return wild(pat + 1, s + 1);
}
static void add_names(Find *fd, const char *hostdir, const char *mask) {
#ifdef __EMSCRIPTEN__
  for (int i = 0; i < remote_n; i++) { // files still on the server belong to the listing too
    char full[1100];
    snprintf(full, sizeof full, "%s/%s", root_game, remotes[i].name);
    char *base = strrchr(full, '/');
    *base++ = 0;
    if (strcasecmp(full, hostdir) || !wild(mask, base) || strlen(base) >= 260) continue;
    int dup = 0;
    for (int k = 0; k < fd->n; k++) if (!strcasecmp(fd->names[k], base)) dup = 1;
    if (dup) continue;
    fd->names = realloc(fd->names, (size_t)(fd->n + 1) * 260);
    strcpy(fd->names[fd->n++], base);
  }
#endif
  DIR *d = opendir(hostdir);
  if (!d) return;
  struct dirent *e;
  while ((e = readdir(d))) {
    if (e->d_name[0] == '.' && (!e->d_name[1] || (e->d_name[1] == '.' && !e->d_name[2]))) continue;
    if (!strcmp(e->d_name, ".DS_Store") || strlen(e->d_name) >= 260) continue;
    if (!wild(mask, e->d_name) && !(strchr(mask, '.') && !strchr(e->d_name, '.') && !strcmp(mask, "*.*"))) continue;
    int dup = 0;
    for (int i = 0; i < fd->n; i++) if (!strcasecmp(fd->names[i], e->d_name)) dup = 1;
    if (dup) continue;
    fd->names = realloc(fd->names, (size_t)(fd->n + 1) * 260);
    strcpy(fd->names[fd->n++], e->d_name);
  }
  closedir(d);
}
static int fill_find(Find *fd, uint32_t o) {
  while (fd->at < fd->n) {
    const char *name = fd->names[fd->at++];
    char g[1400], ex[1100];
    struct stat st;
    snprintf(g, sizeof g, "%s\\%s", fd->dir, name);
    if (!host_existing(g, ex, sizeof ex, &st)) continue;
    memset(P(o), 0, 320);
    w32(o, S_ISDIR(st.st_mode) ? 0x10 : 0x20);
    w64(o + 4, filetime(st.st_mtime)); w64(o + 12, filetime(st.st_mtime)); w64(o + 20, filetime(st.st_mtime));
    w32(o + 28, (uint32_t)((uint64_t)st.st_size >> 32));
    w32(o + 32, (uint32_t)st.st_size);
    strcpy(P(o + 44), name);
    return 1;
  }
  return 0;
}
static void k_FindFirstFileA(Cpu *c) { // (pattern, find data)
  char full[1024], user[1100], game[1100];
  win_full(P(ARG(0)), full, sizeof full);
  char *slash = strrchr(full, '\\');
  const char *mask = slash + 1;
  Find *fd = 0;
  uint32_t i;
  for (i = 0; i < 64; i++) if (!finds[i].used) { fd = &finds[i]; break; }
  if (!fd) { last_error = 4; RET(2, INVALID); }
  memset(fd, 0, sizeof *fd);
  char mk[300];
  snprintf(mk, sizeof mk, "%s", mask);
  *slash = 0;
  snprintf(fd->dir, sizeof fd->dir, "%s", full);
  host_paths(fd->dir, user, game, sizeof user);
  add_names(fd, user, mk);
  if (game[0]) add_names(fd, game, mk);
  if (rt_trace) fprintf(stderr, "  find \"%s\": %d names\n", P(ARG(0)), fd->n);
  if (!fill_find(fd, ARG(1))) { free(fd->names); last_error = 2; RET(2, INVALID); }
  fd->used = 1;
  RET(2, HFIND0 + 4 * i);
}
static void k_FindNextFileA(Cpu *c) {
  uint32_t i = (ARG(0) - HFIND0) / 4;
  if (ARG(0) < HFIND0 || i >= 64 || !finds[i].used) { last_error = 6; RET(2, 0); }
  if (!fill_find(&finds[i], ARG(1))) { last_error = 18; RET(2, 0); }
  RET(2, 1);
}
static void k_FindClose(Cpu *c) {
  uint32_t i = (ARG(0) - HFIND0) / 4;
  if (ARG(0) >= HFIND0 && i < 64 && finds[i].used) { free(finds[i].names); finds[i].used = 0; }
  RET(1, 1);
}
static void k_CloseHandle(Cpu *c) {
  uint32_t h = ARG(0), i = (h - HFILE0) / 4;
  if (threads_close_handle(h)) RET(1, 1);
  if (h >= HFILE0 && i < MAXF && files[i]) { fclose(files[i]); files[i] = 0; free(wpaths[i]); wpaths[i] = 0; }
  i = (h - HMAP0) / 4;
  if (h >= HMAP0 && i < 64) map_file[i] = 0;
  RET(1, 1);
}

// ---- names, attributes, folders ---------------------------------------------------------------------------
static void k_GetFileAttributesA(Cpu *c) {
  char ex[1100];
  struct stat st;
  if (!host_existing(P(ARG(0)), ex, sizeof ex, &st)) { last_error = 2; RET(1, INVALID); }
  RET(1, S_ISDIR(st.st_mode) ? 0x10 : 0x20);
}
static void k_GetFullPathNameA(Cpu *c) { // (name, size, buffer, &file part)
  char full[1024];
  win_full(P(ARG(0)), full, sizeof full);
  uint32_t n = (uint32_t)strlen(full);
  if (n + 1 > ARG(1)) RET(4, n + 1);
  strcpy(P(ARG(2)), full);
  if (ARG(3)) { char *s = strrchr(full, '\\'); w32(ARG(3), s && s[1] ? ARG(2) + (uint32_t)(s + 1 - full) : 0); }
  RET(4, n);
}
static void k_GetShortPathNameA(Cpu *c) {
  uint32_t n = (uint32_t)strlen(P(ARG(0)));
  if (n + 1 > ARG(2)) RET(3, n + 1);
  memmove(P(ARG(1)), P(ARG(0)), n + 1);
  RET(3, n);
}
static void k_CreateDirectoryA(Cpu *c) {
  char user[1100], game[1100], ex[1100];
  struct stat st;
  if (host_existing(P(ARG(0)), ex, sizeof ex, &st)) { last_error = 183; RET(2, 0); }
  host_paths(P(ARG(0)), user, game, sizeof user);
  mkdirs_for(user);
  fs_changed(0);
  RET(2, mkdir(user, 0755) == 0);
}
static void k_DeleteFileA(Cpu *c) { // only what the game itself wrote can be deleted
  char user[1100], game[1100];
  host_paths(P(ARG(0)), user, game, sizeof user);
  fs_changed(0);
  if (unlink(user)) { last_error = 2; RET(1, 0); }
  RET(1, 1);
}
static void k_RemoveDirectoryA(Cpu *c) {
  char user[1100], game[1100];
  host_paths(P(ARG(0)), user, game, sizeof user);
  fs_changed(0);
  RET(1, rmdir(user) == 0);
}
static void k_MoveFileA(Cpu *c) {
  char u1[1100], u2[1100], game[1100];
  host_paths(P(ARG(0)), u1, game, sizeof u1);
  host_paths(P(ARG(1)), u2, game, sizeof u2);
  mkdirs_for(u2);
  fs_changed(0);
  RET(2, rename(u1, u2) == 0);
}
static void k_CopyFileA(Cpu *c) { // (from, to, fail if exists)
  char ex[1100], user[1100], game[1100], buf[65536];
  struct stat st;
  if (!host_existing(P(ARG(0)), ex, sizeof ex, &st)) { last_error = 2; RET(3, 0); }
  host_paths(P(ARG(1)), user, game, sizeof user);
  mkdirs_for(user);
  fs_changed(0);
  FILE *src = fopen(ex, "rb"), *dst = fopen(user, "wb");
  size_t n;
  while (src && dst && (n = fread(buf, 1, sizeof buf, src)) > 0) fwrite(buf, 1, n, dst);
  int ok = src && dst;
  if (src) fclose(src);
  if (dst) fclose(dst);
  RET(3, ok);
}
static void k_GetDiskFreeSpaceA(Cpu *c) {
  if (ARG(1)) w32(ARG(1), 8);
  if (ARG(2)) w32(ARG(2), 512);
  if (ARG(3)) w32(ARG(3), 2000000);
  if (ARG(4)) w32(ARG(4), 20000000);
  RET(5, 1);
}
static void k_GetVolumeInformationA(Cpu *c) { // (root, name, n, &serial, &maxlen, &flags, fsname, n)
  if (ARG(1) && ARG(2)) P(ARG(1))[0] = 0;
  if (ARG(3)) w32(ARG(3), 0x12345678);
  if (ARG(4)) w32(ARG(4), 255);
  if (ARG(5)) w32(ARG(5), 0);
  if (ARG(6) && ARG(7) > 4) strcpy(P(ARG(6)), "NTFS");
  RET(8, 1);
}
static void k_FileTimeToSystemTime(Cpu *c) {
  time_t t = (time_t)(r64(ARG(0)) / 10000000ull - 11644473600ull);
  struct tm *tm = gmtime(&t);
  uint32_t o = ARG(1);
  w16(o, (uint16_t)(tm->tm_year + 1900)); w16(o + 2, (uint16_t)(tm->tm_mon + 1)); w16(o + 4, (uint16_t)tm->tm_wday); w16(o + 6, (uint16_t)tm->tm_mday);
  w16(o + 8, (uint16_t)tm->tm_hour); w16(o + 10, (uint16_t)tm->tm_min); w16(o + 12, (uint16_t)tm->tm_sec); w16(o + 14, 0);
  RET(2, 1);
}
static void k_SystemTimeToFileTime(Cpu *c) {
  struct tm tm = {0};
  uint32_t o = ARG(0);
  tm.tm_year = r16(o) - 1900; tm.tm_mon = r16(o + 2) - 1; tm.tm_mday = r16(o + 6); tm.tm_hour = r16(o + 8); tm.tm_min = r16(o + 10); tm.tm_sec = r16(o + 12);
  w64(ARG(1), filetime(timegm(&tm)));
  RET(2, 1);
}
static void k_CopyFileTime(Cpu *c) { w64(ARG(1), r64(ARG(0))); RET(2, 1); } // local time = UTC here

// ---- .ini files: none exist, so every query returns the caller's default -----------------------------------
static void k_GetPrivateProfileStringA(Cpu *c) { // (section, key, default, buffer, size, file)
  const char *def = ARG(2) ? P(ARG(2)) : "";
  uint32_t n = (uint32_t)strlen(def), cap = ARG(4);
  if (!cap) RET(6, 0);
  if (n >= cap) n = cap - 1;
  memcpy(P(ARG(3)), def, n);
  P(ARG(3))[n] = 0;
  RET(6, n);
}
static void k_GetPrivateProfileIntA(Cpu *c) { RET(4, ARG(2)); }
static void k_GetProfileIntA(Cpu *c) { RET(3, ARG(2)); }

// ---- registry: a small store kept in userdata/registry.txt ------------------------------------------------
typedef struct RegVal { char key[300], name[128]; uint32_t type, size; uint8_t *data; } RegVal;
static RegVal *reg;
static int reg_n;
static char reg_keys[128][300];
#define HKEY0 0x00030000u

static const char *key_name(uint32_t h) {
  switch (h) {
    case 0x80000000u: return "HKCR";
    case 0x80000001u: return "HKCU";
    case 0x80000002u: return "HKLM";
    case 0x80000003u: return "HKU";
  }
  uint32_t i = (h - HKEY0) / 4;
  return (h >= HKEY0 && i < 128 && reg_keys[i][0]) ? reg_keys[i] : 0;
}
static uint32_t key_open(uint32_t parent, const char *sub) {
  const char *p = key_name(parent);
  if (!p) return 0;
  for (uint32_t i = 0; i < 128; i++)
    if (!reg_keys[i][0]) {
      if (sub && sub[0]) snprintf(reg_keys[i], 300, "%s\\%s", p, sub); else snprintf(reg_keys[i], 300, "%s", p);
      return HKEY0 + 4 * i;
    }
  return 0;
}
static int key_exists(const char *full) {
  size_t n = strlen(full);
  if (!strcasecmp(full, "HKCU\\Software") || !strcasecmp(full, "HKLM\\Software")) return 1; // present on every Windows
  for (int i = 0; i < reg_n; i++)
    if (!strncasecmp(reg[i].key, full, n) && (!reg[i].key[n] || reg[i].key[n] == '\\')) return 1;
  return 0;
}
static void a_RegOpenKeyExA(Cpu *c) { // (key, subkey, options, access, &result)
  uint32_t h = key_open(ARG(0), ARG(1) ? P(ARG(1)) : "");
  if (!h) RET(5, 6);
  if (!key_exists(key_name(h))) { if (rt_trace) fprintf(stderr, "  registry key not present: %s\n", key_name(h)); reg_keys[(h - HKEY0) / 4][0] = 0; RET(5, 2); }
  w32(ARG(4), h);
  RET(5, 0);
}
static void a_RegOpenKeyA(Cpu *c) { // (key, subkey, &result)
  uint32_t h = key_open(ARG(0), ARG(1) ? P(ARG(1)) : "");
  if (!h) RET(3, 6);
  if (!key_exists(key_name(h))) { reg_keys[(h - HKEY0) / 4][0] = 0; RET(3, 2); }
  w32(ARG(2), h);
  RET(3, 0);
}
static void a_RegCreateKeyExA(Cpu *c) { // (key, subkey, reserved, class, options, access, security, &result, &disposition)
  uint32_t h = key_open(ARG(0), ARG(1) ? P(ARG(1)) : "");
  if (!h) RET(9, 6);
  w32(ARG(7), h);
  if (ARG(8)) w32(ARG(8), 1);
  RET(9, 0);
}
static void a_RegCreateKeyA(Cpu *c) {
  uint32_t h = key_open(ARG(0), ARG(1) ? P(ARG(1)) : "");
  if (!h) RET(3, 6);
  w32(ARG(2), h);
  RET(3, 0);
}
static void a_RegCloseKey(Cpu *c) {
  uint32_t i = (ARG(0) - HKEY0) / 4;
  if (ARG(0) >= HKEY0 && i < 128) reg_keys[i][0] = 0;
  RET(1, 0);
}
static RegVal *reg_find(const char *key, const char *name) {
  for (int i = 0; i < reg_n; i++)
    if (!strcasecmp(reg[i].key, key) && !strcasecmp(reg[i].name, name)) return &reg[i];
  return 0;
}
static void a_RegQueryValueExA(Cpu *c) { // (key, name, reserved, &type, data, &size)
  const char *k = key_name(ARG(0));
  RegVal *v = k ? reg_find(k, ARG(1) ? P(ARG(1)) : "") : 0;
  if (!v) { if (rt_trace || getenv("MP2_REGLOG")) fprintf(stderr, "  registry value not present: %s \"%s\"\n", k ? k : "?", ARG(1) ? P(ARG(1)) : ""); RET(6, 2); }
  if (ARG(3)) w32(ARG(3), v->type);
  uint32_t cap = ARG(5) ? r32(ARG(5)) : 0;
  if (ARG(5)) w32(ARG(5), v->size);
  if (ARG(4)) { if (cap < v->size) RET(6, 234); memcpy(P(ARG(4)), v->data, v->size); }
  RET(6, 0);
}
static void reg_put(const char *k, const char *name, uint32_t type, const void *data, uint32_t size) {
  RegVal *v = reg_find(k, name);
  if (!v) {
    reg = realloc(reg, (size_t)(reg_n + 1) * sizeof *reg);
    v = &reg[reg_n++];
    memset(v, 0, sizeof *v);
    snprintf(v->key, sizeof v->key, "%s", k);
    snprintf(v->name, sizeof v->name, "%s", name);
  }
  v->type = type;
  v->size = size;
  v->data = realloc(v->data, size ? size : 1);
  memcpy(v->data, data, size);
}
// The registry is kept in userdata/registry.txt, one value per line: key, name, type, hex bytes (tab separated).
static void reg_path(char *out, size_t cap) { snprintf(out, cap, "%s/registry.txt", root_user); }
static void reg_save(void) {
  char path[1100];
  reg_path(path, sizeof path);
  FILE *f = fopen(path, "w");
  if (!f) return;
  for (int i = 0; i < reg_n; i++) {
    fprintf(f, "%s\t%s\t%u\t", reg[i].key, reg[i].name, reg[i].type);
    for (uint32_t j = 0; j < reg[i].size; j++) fprintf(f, "%02x", reg[i].data[j]);
    fputc('\n', f);
  }
  fclose(f);
}
static void reg_default_int(const char *key, const char *name, uint32_t v) { if (!reg_find(key, name)) reg_put(key, name, 4, &v, 4); }
static void reg_default_str(const char *key, const char *name, const char *v) { if (!reg_find(key, name)) reg_put(key, name, 1, v, (uint32_t)strlen(v) + 1); }
static void reg_load(void) {
  char path[1100];
  reg_path(path, sizeof path);
  FILE *f = fopen(path, "r");
  static char line[70000];
  while (f && fgets(line, sizeof line, f)) {
    char *key = line, *name = strchr(key, '\t'), *type = name ? strchr(name + 1, '\t') : 0, *hex = type ? strchr(type + 1, '\t') : 0;
    if (!hex) continue;
    *name++ = 0; *type++ = 0; *hex++ = 0;
    static uint8_t data[32768];
    uint32_t n = 0;
    unsigned b;
    while (n < sizeof data && sscanf(hex + 2 * n, "%2x", &b) == 1) data[n++] = (uint8_t)b;
    reg_put(key, name, (uint32_t)atoi(type), data, n);
  }
  if (f) fclose(f);
  // What the game's settings launcher stores when Play is pressed. With these present, -nodialog starts the game directly.
  const char *vs = "HKCU\\software\\Remedy Entertainment\\Max Payne 2\\Video Settings";
  reg_default_str(vs, "Driver", ADAPTER_NAME);
  reg_default_int(vs, "CPU Driver", 1);      // the Direct3D driver (0 is the software reference, which cannot load level meshes)
  reg_default_int(vs, "HW Acceleration Level", 4); // the driver's id for "D3D HAL HW T&L"
  reg_default_int(vs, "Display Width", 1024);
  reg_default_int(vs, "Display Height", 768);
  reg_default_int(vs, "Display Bits Per Pixel", 32);
  // What the launcher's options page would save. Without "Sounds" the game stays silent.
  static const char adv[] = "HKCU\\software\\Remedy Entertainment\\Max Payne 2\\Advanced Settings";
  reg_default_int(adv, "Sounds", 1);
  reg_default_int(adv, "SoundChannels", 2); // 0 low, 1 medium, 2 high; anything else means no channels
  // Detail settings at the launcher's highest choices. Without them the game picks Medium. Lists are 0 low, 1 medium,
  // 2 high (texture filtering: bilinear, trilinear, anisotropic); switches are 0 off, 1 on. Antialiasing stays off.
  static const char *const high[] = {"TextureFiltering", "TextureColorDepth", "TextureResolution", "CharacterShadows", "Decals",
                                     "Projectiles", "MaterialVariations", "PostProcessEffects"};
  for (unsigned i = 0; i < sizeof high / sizeof *high; i++) reg_default_int(adv, high[i], 2);
  static const char *const on[] = {"PixelShaderSkinning", "CubicEnvironmentMaps", "HighDetailParticles", "HighDetailRagdolls",
                                   "Mirrors", "Flares", "Fogging"};
  for (unsigned i = 0; i < sizeof on / sizeof *on; i++) reg_default_int(adv, on[i], 1);
  // Subtitles on. The game stored "off" in earlier runs, so they are switched on once, by version; after that
  // the player's choice in Options stands.
  static const char port[] = "HKCU\\software\\Max Payne 2 Web";
  RegVal *ver = reg_find(port, "Defaults Version");
  if (!ver || ver->size < 4 || *(uint32_t *)ver->data < 1) {
    uint32_t one = 1;
    reg_put("HKCU\\software\\Remedy Entertainment\\Max Payne 2\\Other Settings", "Subtitles Toggle", 4, &one, 4);
    reg_put(port, "Defaults Version", 4, &one, 4);
    reg_save();
  }
}
static void a_RegSetValueExA(Cpu *c) { // (key, name, reserved, type, data, size)
  const char *k = key_name(ARG(0));
  if (!k) RET(6, 6);
  reg_put(k, ARG(1) ? P(ARG(1)) : "", ARG(3), P(ARG(4)), ARG(5));
  reg_save();
  RET(6, 0);
}

// ---- registration -------------------------------------------------------------------------------------
static void k_GetCurrentDirectoryA(Cpu *c) { // (capacity, buffer)
  uint32_t n = (uint32_t)strlen(cur_dir);
  if (n + 1 > ARG(0)) RET(2, n + 1);
  memcpy(P(ARG(1)), cur_dir, n + 1);
  RET(2, n);
}
static void k_SetCurrentDirectoryA(Cpu *c) {
  char full[1024], buf[1100];
  struct stat st;
  win_full(P(ARG(0)), full, sizeof full);
  if (!host_existing(full, buf, sizeof buf, &st) || !S_ISDIR(st.st_mode)) { last_error = 3; RET(1, 0); }
  snprintf(cur_dir, sizeof cur_dir, "%s", full);
  RET(1, 1);
}
static const struct { const char *name; HostFn fn; } fns[] = {
  {"kernel32.dll!GetCurrentDirectoryA", k_GetCurrentDirectoryA}, {"kernel32.dll!SetCurrentDirectoryA", k_SetCurrentDirectoryA},
  {"kernel32.dll!CreateFileA", k_CreateFileA}, {"kernel32.dll!ReadFile", k_ReadFile}, {"kernel32.dll!WriteFile", k_WriteFile},
  {"kernel32.dll!SetFilePointer", k_SetFilePointer}, {"kernel32.dll!GetFileSize", k_GetFileSize}, {"kernel32.dll!SetEndOfFile", k_SetEndOfFile},
  {"kernel32.dll!FlushFileBuffers", k_FlushFileBuffers}, {"kernel32.dll!GetFileType", k_GetFileType}, {"kernel32.dll!GetFileTime", k_GetFileTime},
  {"kernel32.dll!GetFileInformationByHandle", k_GetFileInformationByHandle}, {"kernel32.dll!CreateFileMappingA", k_CreateFileMappingA},
  {"kernel32.dll!MapViewOfFile", k_MapViewOfFile}, {"kernel32.dll!UnmapViewOfFile", k_UnmapViewOfFile},
  {"kernel32.dll!FindFirstFileA", k_FindFirstFileA}, {"kernel32.dll!FindNextFileA", k_FindNextFileA}, {"kernel32.dll!FindClose", k_FindClose},
  {"kernel32.dll!CloseHandle", k_CloseHandle}, {"kernel32.dll!GetFileAttributesA", k_GetFileAttributesA},
  {"kernel32.dll!GetFullPathNameA", k_GetFullPathNameA}, {"kernel32.dll!GetShortPathNameA", k_GetShortPathNameA},
  {"kernel32.dll!CreateDirectoryA", k_CreateDirectoryA}, {"kernel32.dll!DeleteFileA", k_DeleteFileA},
  {"kernel32.dll!RemoveDirectoryA", k_RemoveDirectoryA}, {"kernel32.dll!MoveFileA", k_MoveFileA}, {"kernel32.dll!CopyFileA", k_CopyFileA},
  {"kernel32.dll!GetDiskFreeSpaceA", k_GetDiskFreeSpaceA}, {"kernel32.dll!GetVolumeInformationA", k_GetVolumeInformationA},
  {"kernel32.dll!FileTimeToSystemTime", k_FileTimeToSystemTime}, {"kernel32.dll!SystemTimeToFileTime", k_SystemTimeToFileTime},
  {"kernel32.dll!FileTimeToLocalFileTime", k_CopyFileTime}, {"kernel32.dll!LocalFileTimeToFileTime", k_CopyFileTime},
  {"kernel32.dll!GetPrivateProfileStringA", k_GetPrivateProfileStringA}, {"kernel32.dll!GetPrivateProfileIntA", k_GetPrivateProfileIntA},
  {"kernel32.dll!GetProfileIntA", k_GetProfileIntA},
  {"advapi32.dll!RegOpenKeyExA", a_RegOpenKeyExA}, {"advapi32.dll!RegOpenKeyA", a_RegOpenKeyA}, {"advapi32.dll!RegCreateKeyExA", a_RegCreateKeyExA},
  {"advapi32.dll!RegCreateKeyA", a_RegCreateKeyA}, {"advapi32.dll!RegCloseKey", a_RegCloseKey},
  {"advapi32.dll!RegQueryValueExA", a_RegQueryValueExA}, {"advapi32.dll!RegSetValueExA", a_RegSetValueExA},
};

void files_init(void) {
  for (unsigned i = 0; i < sizeof fns / sizeof *fns; i++) rt_host_register(fns[i].name, fns[i].fn);
  if (getenv("MP2_GAMEDATA")) root_game = getenv("MP2_GAMEDATA");
  if (getenv("MP2_USERDATA")) root_user = getenv("MP2_USERDATA");
  mkdir(root_user, 0755);
#ifdef __EMSCRIPTEN__
  remote_load();
#endif
  reg_load();
}
