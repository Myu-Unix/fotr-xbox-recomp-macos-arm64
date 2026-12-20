/* XAPI functions replaced at the function level. A lifted function is a weak definition (tools/lift.py), so
 * defining f_XXXXXXXX here replaces it everywhere: direct calls, guest_call and g_lifted. Each replacement
 * gives its reason; the rest of XAPI runs as lifted code on top of the kernel shims (runtime/kernel.c). */
#include "kernel.h"
#include "debuglog.h"
#include <dirent.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define ARG(i) R32(c->esp + 4 + 4 * (i))

static void remove_tree(const char *dir) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    char p[PATH_MAX];
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        struct stat st;
        if (!lstat(p, &st) && S_ISDIR(st.st_mode)) { remove_tree(p); rmdir(p); } else unlink(p);
    }
    closedir(d);
}

/* 0x75CD0, XapiFormatFATVolume (inferred name; called by XMountUtilityDrive and XFormatUtilityDrive):
 * stdcall (PSTRING VolumePath, ULONG BytesPerCluster) -> BOOL. The original writes a FATX file system onto the
 * raw partition through disk IOCTLs. Hard disk partitions are host directories here, so formatting one empties it. */
void f_00075CD0(Cpu *c) {
    uint32_t s = ARG(0);
    char xpath[512], hpath[PATH_MAX];
    uint16_t n = R16(s);
    if (n >= sizeof xpath) n = sizeof xpath - 1;
    memcpy(xpath, g_mem + R32(s + 4), n); xpath[n] = 0;
    int ok = kernel_map_name(xpath, sizeof xpath, hpath, sizeof hpath) &&
             strncasecmp(xpath, "\\Device\\Harddisk0\\Partition", 27) == 0;
    if (ok) { mkdir(hpath, 0755); remove_tree(hpath); kernel_cluster_size(xpath[27], ARG(1)); }
    fprintf(stderr, "[xapi] format %s (cluster %u): %s\n", xpath, ARG(1), ok ? "emptied" : "refused");
    c->eax = (uint32_t)ok;
    c->esp += 4 + 8;
}

/* 0x71C47, OutputDebugStringA (XAPI): stdcall (LPCSTR) -> void. The original passes the string to the kernel's debug
 * service with `int 0x2D`, which the lifter does not translate. 12 call sites in the game, all error reports
 * ("Invalid particle file.", "Failed to find start area.", ...), each followed by a call with "\n"; plus the CRT's
 * runtime error banner (_NMSG_WRITE). Logged by runtime/debuglog.c. */
void f_00071C47(Cpu *c) {
    char buf[1024];
    uint32_t s = ARG(0);
    size_t n = 0;
    if (s) while (n < sizeof buf - 1 && (buf[n] = (char)R8(s + (uint32_t)n))) n++;
    buf[n] = 0;
    debuglog_add("game", buf);
    c->esp += 4 + 4;
}
