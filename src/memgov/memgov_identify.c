/*
 * memgov-identify - reports whether this QNX target runs in QEMU, on bare metal, or cannot tell,
 * with the evidence and the reasons (src/common/mg_platform.h).
 *
 *   memgov-identify            one JSON line: classification, reasons, indicators, evidence
 *   memgov-identify --text     the same for a person
 *   memgov-identify --classify <file>
 *                              classify recorded evidence (a probe's JSON) instead of this machine
 *
 * On QNX it reads CPUID and the system page, and asks the QNX PCI server (libpci's
 * pci_device_find() only, never configuration space), so it is linked dynamically with -lpci. memgov runs it once at start and publishes the result in its
 * telemetry (DCMD_MEMGOV_PLATFORM, the "platform" event and memgovctl's hello).
 */
#define MGP_LIBPCI
#include "../common/mg_platform.h"
#include <errno.h>
#include <stdlib.h>
#ifdef __QNXNTO__
#include <sys/neutrino.h>
#endif

static uint64_t read_ram_bytes(void) {
    FILE *f = fopen("/proc/vm/stats", "r");
    if (!f) return 0;
    char line[160];
    unsigned long long pages = 0;
    while (fgets(line, sizeof line, f)) if (!strncmp(line, "page_count=", 11)) pages = strtoull(line + 11, NULL, 0);
    fclose(f);
    return (uint64_t)pages * 4096u;
}

static void print_text(const mgp_evidence *e, const mgp_result *r) {
    printf("detected: %s\n", mgp_names[r->detected]);
    for (int i = 0; i < r->nwhy; ++i) printf("  because: %s\n", r->why[i]);
    printf("indicators:\n");
    for (int i = 0; i < r->nind; ++i) printf("  [%s] %-17s %s\n", r->ind[i].source, mgp_kind_names[r->ind[i].kind], r->ind[i].text);
    printf("cpuid: %s, %s, family %u model %u stepping %u, hypervisor bit %s%s%s\n", e->cpu_vendor, e->cpu_brand, e->family, e->model,
           e->stepping, e->hv_bit ? "set" : "clear", e->hv_queried ? ", signature " : "", e->hv_queried ? e->hv_signature : "");
    if (e->pci_ok) printf("pci: %d devices, host bridge vendor %04x\n", e->pci_devices, e->bridge_vid);
    else printf("pci: unavailable (%s)\n", e->pci_error);
    printf("syspage: %d CPUs, \"%s\"\n", e->ncpu, e->syspage_cpu);
    printf("context (not used to classify): host %s, %llu bytes RAM\n", e->hostname, (unsigned long long)e->ram_bytes);
}

int main(int argc, char **argv) {
    int text = 0;
    const char *from = NULL;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--text")) text = 1;
        else if (!strcmp(argv[i], "--json")) text = 0;
        else if (!strcmp(argv[i], "--classify") && i + 1 < argc) from = argv[++i];
        else { fprintf(stderr, "usage: memgov-identify [--text|--json] [--classify <evidence.json>]\n"); return 2; }
    }
    static mgp_evidence e;
    if (from) {
        static char buf[64 * 1024];
        FILE *f = fopen(from, "rb");
        if (!f) { fprintf(stderr, "memgov-identify: %s: %s\n", from, strerror(errno)); return 2; }
        size_t n = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        buf[n] = 0;
        if (mgp_parse(buf, n, &e) != 0) { fprintf(stderr, "memgov-identify: %s is not probe evidence\n", from); return 2; }
    } else {
        mgp_collect_cpuid(&e);
#ifdef __QNXNTO__
        mgp_collect_syspage(&e);
        mgp_collect_pci(&e);
#else
        snprintf(e.pci_error, sizeof e.pci_error, "not a QNX target");
#endif
        e.ram_bytes = read_ram_bytes();
    }
    static mgp_result r;
    mgp_classify(&e, &r);
    if (text) { print_text(&e, &r); return 0; }
    static char out[16384];
    mw_buf w;
    mw_init(&w, out, sizeof out);
    mgp_json(&w, &e, &r);
    if (w.overflow) { fprintf(stderr, "memgov-identify: output too large\n"); return 1; }
    printf("%s\n", out);
    return 0;
}
