/*
 * mg_platform.h - where is this QNX target running? (portable C99, header-only)
 *
 * The answer is one of "qemu", "bare-metal" or "unknown", plus the evidence it rests on and
 * every reason in plain words. The probe looks only at what the machine itself reports from inside
 * QNX, through interfaces that the installed QNX 8.0 x86-64 target provides:
 *
 *   cpuid    the CPUID instruction: vendor, brand, family/model, the hypervisor-present bit
 *            (leaf 1, ECX bit 31) and, only when that bit is set, the hypervisor signature (leaf
 *            0x40000000)
 *   pci      questions to the QNX PCI server through libpci's pci_device_find(): how many devices
 *            it enumerated, whether any device has a given vendor/device ID, and which vendor's
 *            host bridge sits at 00:00.0. Only pci_device_find() is used: it is answered by the
 *            server from its own table. The probe never reads PCI configuration space, because
 *            libpci does those reads in the calling process through the hardware module, and a
 *            reader that dies there can leave every later configuration read on the machine
 *            spinning (observed on the AMD bare-metal target on 2026-12-09 with an earlier version of
 *            this probe).
 *   syspage  the CPU name and count the startup program recorded in the system page
 *
 * Classification needs two independent sources that agree:
 *   qemu        CPUID says a hypervisor is present, and PCI shows a device that only QEMU provides
 *               (vendor 1b36, or the 1234:1111 QEMU/Bochs display)
 *   bare-metal  CPUID reports no hypervisor, and the PCI server shows a host bridge at 00:00.0 from
 *               a physical chipset vendor, with no virtual device and no chipset that QEMU
 *               emulates. A missing hypervisor bit alone is never enough.
 *   unknown     anything else: not enough evidence, conflicting evidence, or another hypervisor.
 *               The reasons say which.
 * The host name, the SSH port, the RAM size and the CPU brand string (QEMU's EPYC model reads "AMD
 * EPYC") are recorded as context and are never used to classify.
 *
 * The collectors (mgp_collect_*) run on the target. mgp_classify, mgp_json and mgp_parse are
 * pure, so recorded evidence (tests/fixtures/platform/) can be classified on any host.
 */
#ifndef MG_PLATFORM_H
#define MG_PLATFORM_H

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "mg_json.h"

#define MGP_VERSION "memgov-identify 1"
#define MGP_MAX_IND 24
#define MGP_MAX_WHY 8
#define MGP_ANY_DID 0xffffu

enum { MGP_UNKNOWN, MGP_QEMU, MGP_BAREMETAL };
static const char *const mgp_names[] = { "unknown", "qemu", "bare-metal" };

/* indicator kinds */
enum { MGP_I_QEMU, MGP_I_VIRTUAL, MGP_I_OTHER_HV, MGP_I_PHYSICAL, MGP_I_ABSENT };
static const char *const mgp_kind_names[] = { "qemu", "virtual", "other-hypervisor", "physical", "no-virtualization" };

/* The PCI questions, always the same list (so that recorded evidence stays comparable). */
static const struct { uint16_t vid, did; int kind; const char *name; } mgp_pci_queries[] = {
    { 0x1b36, MGP_ANY_DID, MGP_I_QEMU, "Red Hat QEMU device" },
    { 0x1234, 0x1111, MGP_I_QEMU, "QEMU/Bochs standard display" },
    { 0x1af4, MGP_ANY_DID, MGP_I_VIRTUAL, "virtio device (QEMU or another virtio VMM)" },
    { 0x8086, 0x29c0, MGP_I_VIRTUAL, "Q35 host bridge, the chipset QEMU emulates" },
    { 0x8086, 0x1237, MGP_I_VIRTUAL, "i440FX host bridge, the chipset QEMU emulates" },
    { 0x80ee, MGP_ANY_DID, MGP_I_OTHER_HV, "VirtualBox device" },
    { 0x15ad, MGP_ANY_DID, MGP_I_OTHER_HV, "VMware device" },
    { 0x1414, MGP_ANY_DID, MGP_I_OTHER_HV, "Microsoft Hyper-V device" },
    { 0x5853, MGP_ANY_DID, MGP_I_OTHER_HV, "Xen device" },
    { 0x1ab8, MGP_ANY_DID, MGP_I_OTHER_HV, "Parallels device" },
};
#define MGP_NQ ((int)(sizeof mgp_pci_queries / sizeof mgp_pci_queries[0]))

/* Host-bridge vendors asked about 00:00.0 (class 06/00) */
static const struct { uint16_t vid; const char *name; } mgp_bridge_vendors[] = {
    { 0x1022, "AMD" }, { 0x8086, "Intel" }, { 0x10de, "NVIDIA" }, { 0x1106, "VIA" }, { 0x1039, "SiS" }, { 0x1166, "ServerWorks" },
};
#define MGP_NBV ((int)(sizeof mgp_bridge_vendors / sizeof mgp_bridge_vendors[0]))

/* CPUID hypervisor signatures (leaf 0x40000000, EBX ECX EDX) */
static const struct { const char *sig; int kind; const char *name; } mgp_hv_sigs[] = {
    { "TCGTCGTCGTCG", MGP_I_QEMU, "QEMU TCG (software emulation)" },
    { "KVMKVMKVM", MGP_I_VIRTUAL, "KVM (QEMU or another KVM-based VMM)" },
    { "Linux KVM Hv", MGP_I_VIRTUAL, "KVM with Hyper-V enlightenments" },
    { "VBoxVBoxVBox", MGP_I_OTHER_HV, "VirtualBox" },
    { "VMwareVMware", MGP_I_OTHER_HV, "VMware" },
    { "Microsoft Hv", MGP_I_OTHER_HV, "Microsoft Hyper-V" },
    { "XenVMMXenVMM", MGP_I_OTHER_HV, "Xen" },
    { "bhyve bhyve ", MGP_I_OTHER_HV, "bhyve" },
    { " lrpepyh  vr", MGP_I_OTHER_HV, "Parallels" },
    { "ACRNACRNACRN", MGP_I_OTHER_HV, "ACRN" },
    { "QNXQVMBSQG", MGP_I_OTHER_HV, "QNX Hypervisor" },
};

typedef struct {
    int cpuid_ok;
    char cpu_vendor[13], cpu_brand[49];
    unsigned family, model, stepping;
    int hv_bit;                 /* CPUID.1:ECX[31] */
    int hv_queried;             /* leaf 0x40000000 is read only when the bit is set */
    char hv_signature[13];      /* printable copy; non-printable bytes become '.' */
    char syspage_cpu[64];
    int ncpu;
    int pci_ok;                 /* 1: the PCI server answered */
    char pci_error[96];
    int pci_devices;            /* devices the server enumerated */
    int q_count[16];            /* matches for each mgp_pci_queries entry, same order */
    char q_first[16][12];       /* "bb:dd.f" of the first match, "" when none */
    uint16_t bridge_vid;        /* vendor of the host bridge at 00:00.0; 0 when none of mgp_bridge_vendors */
    char hostname[64];          /* context only */
    uint64_t ram_bytes;         /* context only */
} mgp_evidence;

typedef struct {
    int detected;
    int nind;
    struct { char source[8]; int kind; char text[120]; } ind[MGP_MAX_IND];
    int nwhy;
    char why[MGP_MAX_WHY][200];
} mgp_result;

/* ---------- classification ---------- */

static inline void mgp_ind(mgp_result *r, const char *src, int kind, const char *fmt, ...) {
    if (r->nind >= MGP_MAX_IND) return;
    snprintf(r->ind[r->nind].source, sizeof r->ind[r->nind].source, "%s", src);
    r->ind[r->nind].kind = kind;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(r->ind[r->nind].text, sizeof r->ind[r->nind].text, fmt, ap);
    va_end(ap);
    r->nind++;
}

static inline void mgp_why(mgp_result *r, const char *fmt, ...) {
    if (r->nwhy >= MGP_MAX_WHY) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(r->why[r->nwhy], sizeof r->why[r->nwhy], fmt, ap);
    va_end(ap);
    r->nwhy++;
}

static inline const char *mgp_bridge_name(uint16_t vid) {
    for (int k = 0; k < MGP_NBV; ++k) if (mgp_bridge_vendors[k].vid == vid) return mgp_bridge_vendors[k].name;
    return "?";
}

static inline void mgp_classify(const mgp_evidence *e, mgp_result *r) {
    memset(r, 0, sizeof *r);
    int cpu_virt = 0, cpu_qemu = 0, cpu_other = 0, pci_qemu = 0, pci_virt = 0, pci_other = 0, pci_phys = 0;
    const char *other_name = NULL;

    if (e->cpuid_ok) {
        if (e->hv_bit) { cpu_virt = 1; mgp_ind(r, "cpuid", MGP_I_VIRTUAL, "hypervisor-present bit set (CPUID.1:ECX[31])"); }
        if (e->hv_queried && e->hv_signature[0]) {
            int known = 0;
            for (size_t k = 0; k < sizeof mgp_hv_sigs / sizeof mgp_hv_sigs[0]; ++k) {
                if (strncmp(e->hv_signature, mgp_hv_sigs[k].sig, strlen(mgp_hv_sigs[k].sig))) continue;
                known = 1;
                cpu_virt = 1;
                if (mgp_hv_sigs[k].kind == MGP_I_QEMU) cpu_qemu = 1;
                if (mgp_hv_sigs[k].kind == MGP_I_OTHER_HV) { cpu_other = 1; other_name = mgp_hv_sigs[k].name; }
                mgp_ind(r, "cpuid", mgp_hv_sigs[k].kind, "hypervisor signature \"%s\": %s", e->hv_signature, mgp_hv_sigs[k].name);
                break;
            }
            if (!known) { cpu_virt = 1; mgp_ind(r, "cpuid", MGP_I_VIRTUAL, "unrecognized hypervisor signature \"%s\"", e->hv_signature); }
        }
        if (!cpu_virt) mgp_ind(r, "cpuid", MGP_I_ABSENT, "no hypervisor-present bit (absence of evidence, not proof)");
    }

    if (e->pci_ok) {
        for (int k = 0; k < MGP_NQ; ++k) {
            if (e->q_count[k] <= 0) continue;
            int kind = mgp_pci_queries[k].kind;
            if (kind == MGP_I_QEMU) pci_qemu = 1;
            if (kind == MGP_I_VIRTUAL) pci_virt = 1;
            if (kind == MGP_I_OTHER_HV) { pci_other = 1; other_name = mgp_pci_queries[k].name; }
            if (mgp_pci_queries[k].did == MGP_ANY_DID)
                mgp_ind(r, "pci", kind, "%d device(s) with vendor %04x, first at %s: %s", e->q_count[k], mgp_pci_queries[k].vid, e->q_first[k], mgp_pci_queries[k].name);
            else
                mgp_ind(r, "pci", kind, "%04x:%04x at %s: %s", mgp_pci_queries[k].vid, mgp_pci_queries[k].did, e->q_first[k], mgp_pci_queries[k].name);
        }
        if (e->bridge_vid && !pci_qemu && !pci_virt && !pci_other) {
            pci_phys = 1;
            mgp_ind(r, "pci", MGP_I_PHYSICAL, "host bridge at 00:00.0 from %s (%04x), not a chipset QEMU emulates; %d devices, none virtual",
                    mgp_bridge_name(e->bridge_vid), e->bridge_vid, e->pci_devices);
        }
    }

    if (cpu_other || pci_other) {
        r->detected = MGP_UNKNOWN;
        mgp_why(r, "evidence of a hypervisor other than QEMU (%s); this probe recognizes only QEMU and bare metal", other_name ? other_name : "?");
    } else if (cpu_qemu || pci_qemu) {
        if (cpu_virt && pci_qemu) {
            r->detected = MGP_QEMU;
            mgp_why(r, "CPUID reports a hypervisor%s and the PCI server lists a device only QEMU provides: two independent sources agree",
                    cpu_qemu ? " (QEMU TCG signature)" : "");
        } else if (!e->pci_ok) {
            r->detected = MGP_UNKNOWN;
            mgp_why(r, "CPUID reports QEMU, but PCI evidence is unavailable (%s); two independent sources are required", e->pci_error[0] ? e->pci_error : "not collected");
        } else if (pci_qemu && !cpu_virt) {
            r->detected = MGP_UNKNOWN;
            mgp_why(r, "conflict: the PCI server lists QEMU devices but CPUID reports no hypervisor%s", e->cpuid_ok ? "" : " (CPUID unavailable)");
        } else {
            r->detected = MGP_UNKNOWN;
            mgp_why(r, "conflict: CPUID reports QEMU TCG but no PCI device is QEMU-specific");
        }
    } else if (cpu_virt || pci_virt) {
        r->detected = MGP_UNKNOWN;
        mgp_why(r, "virtualized (%s), but nothing identifies QEMU specifically", cpu_virt ? "CPUID reports a hypervisor" : "the PCI server lists virtual devices");
    } else if (pci_phys && e->cpuid_ok) {
        r->detected = MGP_BAREMETAL;
        mgp_why(r, "CPUID reports no hypervisor and the PCI server lists a physical host bridge with no virtual device: two independent sources agree");
    } else {
        r->detected = MGP_UNKNOWN;
        if (!e->cpuid_ok) mgp_why(r, "CPUID evidence unavailable");
        if (!e->pci_ok) mgp_why(r, "PCI evidence unavailable (%s)", e->pci_error[0] ? e->pci_error : "not collected");
        else if (!pci_phys) mgp_why(r, "no positive physical evidence on PCI (no host bridge of a known chipset vendor at 00:00.0)");
        mgp_why(r, "a missing hypervisor bit alone does not prove bare metal");
    }
}

/* ---------- JSON ---------- */

static inline void mgp_json(mw_buf *w, const mgp_evidence *e, const mgp_result *r) {
    mw(w, "{\"probe\":\"%s\",\"detected\":\"%s\",\"reasons\":[", MGP_VERSION, mgp_names[r->detected]);
    for (int i = 0; i < r->nwhy; ++i) { mw(w, "%s", i ? "," : ""); mw_str(w, r->why[i]); }
    mw(w, "],\"indicators\":[");
    for (int i = 0; i < r->nind; ++i) {
        mw(w, "%s{\"source\":\"%s\",\"kind\":\"%s\",\"text\":", i ? "," : "", r->ind[i].source, mgp_kind_names[r->ind[i].kind]);
        mw_str(w, r->ind[i].text);
        mw(w, "}");
    }
    mw(w, "],\"evidence\":{\"cpuid\":{\"available\":%s,\"vendor\":", e->cpuid_ok ? "true" : "false");
    mw_str(w, e->cpu_vendor);
    mw(w, ",\"brand\":");
    mw_str(w, e->cpu_brand);
    mw(w, ",\"family\":%u,\"model\":%u,\"stepping\":%u,\"hypervisor_bit\":%s,\"hypervisor_leaf_read\":%s,\"hypervisor_signature\":", e->family, e->model,
       e->stepping, e->hv_bit ? "true" : "false", e->hv_queried ? "true" : "false");
    mw_str(w, e->hv_signature);
    mw(w, "},\"pci\":{\"available\":%s,\"error\":", e->pci_ok ? "true" : "false");
    mw_str(w, e->pci_error);
    mw(w, ",\"devices\":%d,\"host_bridge_vendor\":\"%04x\",\"queries\":[", e->pci_devices, e->bridge_vid);
    for (int k = 0; k < MGP_NQ; ++k) {
        char did[8];
        if (mgp_pci_queries[k].did == MGP_ANY_DID) snprintf(did, sizeof did, "*");
        else snprintf(did, sizeof did, "%04x", mgp_pci_queries[k].did);
        mw(w, "%s{\"id\":\"%04x:%s\",\"count\":%d,\"first\":\"%s\"}", k ? "," : "", mgp_pci_queries[k].vid, did, e->q_count[k], e->q_first[k]);
    }
    mw(w, "]},\"syspage\":{\"cpu\":");
    mw_str(w, e->syspage_cpu);
    mw(w, ",\"cpus\":%d},\"context\":{\"hostname\":", e->ncpu);
    mw_str(w, e->hostname);
    mw(w, ",\"ram_bytes\":%llu,\"note\":\"context only: never used to classify\"}}}", (unsigned long long)e->ram_bytes);
}

/* Reads the "evidence" object of a probe's JSON (or a bare evidence object) back into e.
 * Returns 0, or -1 when the document is not probe evidence. */
static inline int mgp_parse(const char *js, size_t len, mgp_evidence *e) {
    static mj_tok t[1024];
    mj_doc d;
    memset(e, 0, sizeof *e);
    if (mj_parse(&d, js, len, t, 1024) < 0) return -1;
    int ev = mj_get(&d, 0, "evidence");
    if (ev < 0) ev = 0;
    int c = mj_get(&d, ev, "cpuid"), p = mj_get(&d, ev, "pci"), s = mj_get(&d, ev, "syspage"), x = mj_get(&d, ev, "context");
    if (c < 0 || p < 0) return -1;
    e->cpuid_ok = mj_bool(&d, mj_get(&d, c, "available"), 0);
    mj_str(&d, mj_get(&d, c, "vendor"), e->cpu_vendor, sizeof e->cpu_vendor);
    mj_str(&d, mj_get(&d, c, "brand"), e->cpu_brand, sizeof e->cpu_brand);
    e->family = (unsigned)mj_int(&d, mj_get(&d, c, "family"), 0);
    e->model = (unsigned)mj_int(&d, mj_get(&d, c, "model"), 0);
    e->stepping = (unsigned)mj_int(&d, mj_get(&d, c, "stepping"), 0);
    e->hv_bit = mj_bool(&d, mj_get(&d, c, "hypervisor_bit"), 0);
    e->hv_queried = mj_bool(&d, mj_get(&d, c, "hypervisor_leaf_read"), 0);
    mj_str(&d, mj_get(&d, c, "hypervisor_signature"), e->hv_signature, sizeof e->hv_signature);
    e->pci_ok = mj_bool(&d, mj_get(&d, p, "available"), 0);
    mj_str(&d, mj_get(&d, p, "error"), e->pci_error, sizeof e->pci_error);
    e->pci_devices = (int)mj_int(&d, mj_get(&d, p, "devices"), 0);
    char hb[8] = "";
    mj_str(&d, mj_get(&d, p, "host_bridge_vendor"), hb, sizeof hb);
    e->bridge_vid = (uint16_t)strtoul(hb, NULL, 16);
    int qs = mj_get(&d, p, "queries");
    for (int i = 0; i < mj_len(&d, qs); ++i) {
        int q = mj_at(&d, qs, i);
        char id[16];
        if (!mj_str(&d, mj_get(&d, q, "id"), id, sizeof id)) return -1;
        for (int k = 0; k < MGP_NQ; ++k) {
            char want[16];
            if (mgp_pci_queries[k].did == MGP_ANY_DID) snprintf(want, sizeof want, "%04x:*", mgp_pci_queries[k].vid);
            else snprintf(want, sizeof want, "%04x:%04x", mgp_pci_queries[k].vid, mgp_pci_queries[k].did);
            if (strcmp(id, want)) continue;
            e->q_count[k] = (int)mj_int(&d, mj_get(&d, q, "count"), 0);
            mj_str(&d, mj_get(&d, q, "first"), e->q_first[k], sizeof e->q_first[k]);
        }
    }
    if (s >= 0) { mj_str(&d, mj_get(&d, s, "cpu"), e->syspage_cpu, sizeof e->syspage_cpu); e->ncpu = (int)mj_int(&d, mj_get(&d, s, "cpus"), 0); }
    if (x >= 0) { mj_str(&d, mj_get(&d, x, "hostname"), e->hostname, sizeof e->hostname); e->ram_bytes = mj_u64(&d, mj_get(&d, x, "ram_bytes"), 0); }
    return 0;
}

/* ---------- collectors (run on the target) ---------- */

#if defined(__x86_64__) || defined(__i386__)
static inline void mgp_cpuid_raw(uint32_t leaf, uint32_t sub, uint32_t r[4]) {
    __asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(sub));
}
static inline void mgp_printable(char *dst, const uint32_t *regs, int n) {
    memcpy(dst, regs, (size_t)n * 4);
    dst[n * 4] = 0;
    for (int i = 0; i < n * 4; ++i) if (dst[i] && (dst[i] < 0x20 || dst[i] > 0x7e)) dst[i] = '.';
}
static inline void mgp_collect_cpuid(mgp_evidence *e) {
    uint32_t r[4], v[3];
    mgp_cpuid_raw(0, 0, r);
    v[0] = r[1]; v[1] = r[3]; v[2] = r[2];
    mgp_printable(e->cpu_vendor, v, 3);
    mgp_cpuid_raw(1, 0, r);
    unsigned fam = (r[0] >> 8) & 0xf, mod = (r[0] >> 4) & 0xf;
    if (fam == 0xf) fam += (r[0] >> 20) & 0xff;
    if (fam == 0x6 || fam >= 0xf) mod |= ((r[0] >> 16) & 0xf) << 4;
    e->family = fam; e->model = mod; e->stepping = r[0] & 0xf;
    e->hv_bit = (r[2] >> 31) & 1;
    if (e->hv_bit) {
        mgp_cpuid_raw(0x40000000u, 0, r);
        uint32_t s[3] = { r[1], r[2], r[3] };
        mgp_printable(e->hv_signature, s, 3);
        e->hv_queried = 1;
    }
    mgp_cpuid_raw(0x80000000u, 0, r);
    if (r[0] >= 0x80000004u) {
        uint32_t b[12];
        for (uint32_t k = 0; k < 3; ++k) { mgp_cpuid_raw(0x80000002u + k, 0, r); memcpy(&b[k * 4], r, 16); }
        mgp_printable(e->cpu_brand, b, 12);
        size_t lead = strspn(e->cpu_brand, " ");
        if (lead) memmove(e->cpu_brand, e->cpu_brand + lead, strlen(e->cpu_brand + lead) + 1);
        size_t n = strlen(e->cpu_brand);
        while (n && e->cpu_brand[n - 1] == ' ') e->cpu_brand[--n] = 0;
    }
    e->cpuid_ok = 1;
}
#else
static inline void mgp_collect_cpuid(mgp_evidence *e) { (void)e; }
#endif

#ifdef __QNXNTO__
#include <sys/syspage.h>
#include <unistd.h>
static inline void mgp_collect_syspage(mgp_evidence *e) {
    if (!_syspage_ptr) return;
    e->ncpu = _syspage_ptr->num_cpu;
    const struct cpuinfo_entry *ci = SYSPAGE_ENTRY(cpuinfo);
    const char *strings = SYSPAGE_ENTRY(strings)->data;
    if (ci && strings) snprintf(e->syspage_cpu, sizeof e->syspage_cpu, "%s", strings + ci->name);
    gethostname(e->hostname, sizeof e->hostname - 1);
}
#ifdef MGP_LIBPCI
#include <pci/pci.h>
static inline void mgp_bdf_text(char *out, size_t n, pci_bdf_t b) {
    snprintf(out, n, "%02x:%02x.%x", (unsigned)PCI_BUS(b), (unsigned)PCI_DEV(b), (unsigned)PCI_FUNC(b));
}
/* Only pci_device_find(): the server answers from its table, nothing touches configuration space. */
static inline void mgp_collect_pci(mgp_evidence *e) {
    e->pci_devices = 0;
    for (uint_t idx = 0; idx < 1024; ++idx) {
        if (pci_device_find(idx, PCI_VID_ANY, PCI_DID_ANY, PCI_CCODE_ANY) == PCI_BDF_NONE) break;
        e->pci_devices++;
    }
    if (e->pci_devices == 0) { snprintf(e->pci_error, sizeof e->pci_error, "the PCI server listed no device"); return; }
    for (int k = 0; k < MGP_NQ && k < 16; ++k) {
        for (uint_t idx = 0; idx < 256; ++idx) {
            pci_bdf_t b = pci_device_find(idx, mgp_pci_queries[k].vid, mgp_pci_queries[k].did == MGP_ANY_DID ? PCI_DID_ANY : mgp_pci_queries[k].did, PCI_CCODE_ANY);
            if (b == PCI_BDF_NONE) break;
            if (e->q_count[k]++ == 0) mgp_bdf_text(e->q_first[k], sizeof e->q_first[k], b);
        }
    }
    const pci_ccode_t host_bridge = PCI_CCODE(0x06, 0x00, PCI_CCODE_REG_IF_ANY);
    for (int k = 0; k < MGP_NBV && !e->bridge_vid; ++k)
        for (uint_t idx = 0; idx < 64; ++idx) {
            pci_bdf_t b = pci_device_find(idx, mgp_bridge_vendors[k].vid, PCI_DID_ANY, host_bridge);
            if (b == PCI_BDF_NONE) break;
            if (PCI_BUS(b) == 0 && PCI_DEV(b) == 0 && PCI_FUNC(b) == 0) { e->bridge_vid = mgp_bridge_vendors[k].vid; break; }
        }
    e->pci_ok = 1;
}
#endif
#endif

#endif
