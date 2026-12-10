/*
 * Tests of the target identification (src/common/mg_platform.h).
 *
 *   gcc -std=gnu11 -Wall -Wextra -Werror tests/memgov_platform_test.c -o t && ./t tests/fixtures/platform
 *
 * Two kinds of input, never mixed up:
 *   live captures   tests/fixtures/platform/live-*.json: the exact output of memgov-identify on a
 *                   real target (QEMU guest, AMD bare-metal laptop), recorded on the date in the name
 *   synthetic cases built below in code: ambiguous and conflicting evidence that no available
 *                   machine produces (another hypervisor, a hidden hypervisor bit, no PCI server...)
 * Legacy: a memgov hello from before the platform report must still parse, with no platform.
 * Prints MEMGOV_PLATFORM_TEST_PASS when every check passes.
 */
#include "../src/common/mg_platform.h"
#include <stdlib.h>

static int failures, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static int has_kind(const mgp_result *r, int kind) {
    for (int i = 0; i < r->nind; ++i) if (r->ind[i].kind == kind) return 1;
    return 0;
}
static int why_has(const mgp_result *r, const char *s) {
    for (int i = 0; i < r->nwhy; ++i) if (strstr(r->why[i], s)) return 1;
    return 0;
}
static int qidx(uint16_t vid, uint16_t did) {
    for (int k = 0; k < MGP_NQ; ++k) if (mgp_pci_queries[k].vid == vid && mgp_pci_queries[k].did == did) return k;
    return -1;
}

static char *slurp(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    static char buf[65536];
    *n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[*n] = 0;
    return buf;
}

/* A QEMU guest as the live capture shows it, built by hand so the synthetic cases can vary it. */
static void qemu_like(mgp_evidence *e) {
    memset(e, 0, sizeof *e);
    e->cpuid_ok = 1;
    snprintf(e->cpu_vendor, sizeof e->cpu_vendor, "AuthenticAMD");
    snprintf(e->cpu_brand, sizeof e->cpu_brand, "AMD EPYC Processor");
    e->family = 23; e->model = 1;
    e->hv_bit = 1; e->hv_queried = 1;
    snprintf(e->hv_signature, sizeof e->hv_signature, "TCGTCGTCGTCG");
    e->pci_ok = 1; e->pci_devices = 7;
    e->q_count[qidx(0x1234, 0x1111)] = 1; snprintf(e->q_first[qidx(0x1234, 0x1111)], 12, "00:01.0");
    e->q_count[qidx(0x8086, 0x29c0)] = 1; snprintf(e->q_first[qidx(0x8086, 0x29c0)], 12, "00:00.0");
    e->bridge_vid = 0x8086;
    snprintf(e->hostname, sizeof e->hostname, "qnx-amd");
}

static void bare_like(mgp_evidence *e) {
    memset(e, 0, sizeof *e);
    e->cpuid_ok = 1;
    snprintf(e->cpu_vendor, sizeof e->cpu_vendor, "AuthenticAMD");
    snprintf(e->cpu_brand, sizeof e->cpu_brand, "AMD Ryzen 5 3500U with Radeon Vega Mobile Gfx");
    e->family = 23; e->model = 24;
    e->pci_ok = 1; e->pci_devices = 26;
    e->bridge_vid = 0x1022;
    snprintf(e->hostname, sizeof e->hostname, "qnx-amd");
}

static void live_fixtures(const char *dir) {
    const char *names[] = { "live-qemu-tcg-epyc-2026-12-09.json", "live-amd-ryzen-2026-12-09.json" };
    const int want[] = { MGP_QEMU, MGP_BAREMETAL };
    for (int i = 0; i < 2; ++i) {
        char path[512];
        snprintf(path, sizeof path, "%s/%s", dir, names[i]);
        size_t n = 0;
        char *js = slurp(path, &n);
        CHECK(js != NULL, "live capture %s is missing", path);
        if (!js) continue;
        static mgp_evidence e;
        CHECK(mgp_parse(js, n, &e) == 0, "%s does not parse as probe evidence", names[i]);
        static mgp_result r;
        mgp_classify(&e, &r);
        CHECK(r.detected == want[i], "%s: classified %s, want %s", names[i], mgp_names[r.detected], mgp_names[want[i]]);
        /* the recorded verdict is what the target said; re-classifying the same evidence must agree */
        char recorded[32] = "";
        static mj_tok t[1024];
        mj_doc d;
        if (mj_parse(&d, js, n, t, 1024) > 0) mj_str(&d, mj_get(&d, 0, "detected"), recorded, sizeof recorded);
        CHECK(!strcmp(recorded, mgp_names[want[i]]), "%s: the target itself said %s", names[i], recorded);
        /* round trip: the JSON this host writes parses back to the same verdict */
        static char out[16384];
        mw_buf w;
        mw_init(&w, out, sizeof out);
        mgp_json(&w, &e, &r);
        static mgp_evidence e2;
        static mgp_result r2;
        CHECK(!w.overflow && mgp_parse(out, w.len, &e2) == 0, "%s: round trip", names[i]);
        mgp_classify(&e2, &r2);
        CHECK(r2.detected == r.detected && e2.bridge_vid == e.bridge_vid && e2.hv_bit == e.hv_bit, "%s: round trip changed the evidence", names[i]);
    }
}

static void synthetic(void) {
    static mgp_evidence e;
    static mgp_result r;

    qemu_like(&e);
    mgp_classify(&e, &r);
    CHECK(r.detected == MGP_QEMU, "QEMU-like evidence: %s", mgp_names[r.detected]);
    CHECK(has_kind(&r, MGP_I_QEMU) && has_kind(&r, MGP_I_VIRTUAL), "QEMU indicators listed");

    /* each single source alone is not enough */
    qemu_like(&e); e.pci_ok = 0; snprintf(e.pci_error, sizeof e.pci_error, "no PCI server"); memset(e.q_count, 0, sizeof e.q_count);
    mgp_classify(&e, &r);
    CHECK(r.detected == MGP_UNKNOWN && why_has(&r, "two independent sources"), "TCG signature without PCI: %s", mgp_names[r.detected]);

    qemu_like(&e); e.hv_bit = 0; e.hv_queried = 0; e.hv_signature[0] = 0;
    mgp_classify(&e, &r);
    CHECK(r.detected == MGP_UNKNOWN && why_has(&r, "conflict"), "QEMU devices with no hypervisor bit (hidden): %s", mgp_names[r.detected]);

    qemu_like(&e); memset(e.q_count, 0, sizeof e.q_count); e.bridge_vid = 0x1022;
    mgp_classify(&e, &r);
    CHECK(r.detected == MGP_UNKNOWN && why_has(&r, "conflict"), "TCG signature but physical-looking PCI: %s", mgp_names[r.detected]);

    /* the EPYC brand, the host name and the RAM size never decide anything */
    bare_like(&e); snprintf(e.cpu_brand, sizeof e.cpu_brand, "AMD EPYC Processor"); e.ram_bytes = 2147483648ull;
    snprintf(e.hostname, sizeof e.hostname, "qemu-guest");
    mgp_classify(&e, &r);
    CHECK(r.detected == MGP_BAREMETAL, "EPYC brand string alone made it %s", mgp_names[r.detected]);
    qemu_like(&e); snprintf(e.cpu_brand, sizeof e.cpu_brand, "AMD Ryzen 5 3500U with Radeon Vega Mobile Gfx"); e.ram_bytes = 7468675072ull;
    mgp_classify(&e, &r);
    CHECK(r.detected == MGP_QEMU, "a Ryzen brand string in QEMU made it %s", mgp_names[r.detected]);

    /* bare metal needs positive physical evidence, not only a missing hypervisor bit */
    bare_like(&e);
    mgp_classify(&e, &r);
    CHECK(r.detected == MGP_BAREMETAL && has_kind(&r, MGP_I_PHYSICAL), "bare-metal-like evidence: %s", mgp_names[r.detected]);
    bare_like(&e); e.pci_ok = 0; snprintf(e.pci_error, sizeof e.pci_error, "pci-server not running"); e.bridge_vid = 0;
    mgp_classify(&e, &r);
    CHECK(r.detected == MGP_UNKNOWN && why_has(&r, "does not prove bare metal"), "no hypervisor bit and no PCI: %s", mgp_names[r.detected]);
    bare_like(&e); e.bridge_vid = 0;
    mgp_classify(&e, &r);
    CHECK(r.detected == MGP_UNKNOWN, "no host bridge of a known vendor: %s", mgp_names[r.detected]);
    bare_like(&e); e.cpuid_ok = 0;
    mgp_classify(&e, &r);
    CHECK(r.detected == MGP_UNKNOWN, "no CPUID: %s", mgp_names[r.detected]);

    /* virtual, but not QEMU: unknown with the reason */
    bare_like(&e); e.q_count[qidx(0x8086, 0x29c0)] = 1; e.bridge_vid = 0x8086;
    mgp_classify(&e, &r);
    CHECK(r.detected == MGP_UNKNOWN, "Q35 chipset with no hypervisor bit: %s", mgp_names[r.detected]);
    bare_like(&e); e.hv_bit = 1; e.hv_queried = 1; snprintf(e.hv_signature, sizeof e.hv_signature, "KVMKVMKVM");
    mgp_classify(&e, &r);
    CHECK(r.detected == MGP_UNKNOWN && why_has(&r, "nothing identifies QEMU"), "KVM signature, physical-looking PCI: %s", mgp_names[r.detected]);
    qemu_like(&e); snprintf(e.hv_signature, sizeof e.hv_signature, "KVMKVMKVM");
    mgp_classify(&e, &r);
    CHECK(r.detected == MGP_QEMU, "QEMU with KVM (hypervisor bit + QEMU display): %s", mgp_names[r.detected]);
    qemu_like(&e); snprintf(e.hv_signature, sizeof e.hv_signature, "VBoxVBoxVBox");
    mgp_classify(&e, &r);
    CHECK(r.detected == MGP_UNKNOWN && has_kind(&r, MGP_I_OTHER_HV) && why_has(&r, "VirtualBox"), "VirtualBox signature: %s", mgp_names[r.detected]);
    bare_like(&e); e.q_count[qidx(0x15ad, MGP_ANY_DID)] = 3;
    mgp_classify(&e, &r);
    CHECK(r.detected == MGP_UNKNOWN && why_has(&r, "VMware"), "VMware devices: %s", mgp_names[r.detected]);
    bare_like(&e); e.hv_bit = 1; e.hv_queried = 1; snprintf(e.hv_signature, sizeof e.hv_signature, "Microsoft Hv");
    mgp_classify(&e, &r);
    CHECK(r.detected == MGP_UNKNOWN && why_has(&r, "Hyper-V"), "Hyper-V signature: %s", mgp_names[r.detected]);
    qemu_like(&e); snprintf(e.hv_signature, sizeof e.hv_signature, "QNXQVMBSQG..");
    mgp_classify(&e, &r);
    CHECK(r.detected == MGP_UNKNOWN && why_has(&r, "QNX Hypervisor"), "QNX Hypervisor signature: %s", mgp_names[r.detected]);
    qemu_like(&e); snprintf(e.hv_signature, sizeof e.hv_signature, "Unknown.HV..");
    mgp_classify(&e, &r);
    CHECK(r.detected == MGP_QEMU, "unrecognized signature + QEMU display: %s", mgp_names[r.detected]);

    /* every verdict carries at least one reason, and the output is valid JSON */
    static char out[16384];
    mw_buf w;
    mw_init(&w, out, sizeof out);
    mgp_json(&w, &e, &r);
    static mj_tok t[1024];
    mj_doc d;
    CHECK(!w.overflow && mj_parse(&d, out, w.len, t, 1024) > 0 && r.nwhy > 0, "JSON output");

    /* not probe evidence */
    CHECK(mgp_parse("{\"type\":\"hello\"}", 16, &e) == -1, "a hello without evidence is not evidence");
    CHECK(mgp_parse("{\"evidence\":", 12, &e) == -1, "truncated document");
}

/* A memgov hello recorded before the platform report existed (the sessions in docs/sessions) has no "platform"
 * key; readers must treat that as "not recorded", never as unknown or as a classification. */
static void legacy(void) {
    const char *old = "{\"type\":\"hello\",\"version\":3,\"t_ns\":1,\"total\":1073741824,\"free\":536870912,\"level\":\"ok\",\"seq\":1,"
                      "\"tracked\":20,\"subscribers\":0,\"tiers\":{\"normal\":900,\"background\":750},\"dry_run\":false,\"interval_ms\":500,"
                      "\"memgov_pid\":1,\"lease\":{\"active\":false,\"holder\":\"\",\"mode\":\"\",\"ms_left\":0},\"fallbacks\":0}";
    static mj_tok t[256];
    mj_doc d;
    CHECK(mj_parse(&d, old, strlen(old), t, 256) > 0, "legacy hello parses");
    CHECK(mj_get(&d, 0, "platform") < 0, "legacy hello has no platform");
    static mgp_evidence e;
    CHECK(mgp_parse(old, strlen(old), &e) == -1, "legacy hello is not taken for evidence");
}

int main(int argc, char **argv) {
    const char *dir = argc > 1 ? argv[1] : "tests/fixtures/platform";
    live_fixtures(dir);
    synthetic();
    legacy();
    printf("%d checks, %d failed\n", checks, failures);
    if (failures) return 1;
    printf("MEMGOV_PLATFORM_TEST_PASS\n");
    return 0;
}
