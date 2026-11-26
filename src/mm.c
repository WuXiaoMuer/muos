#include "mm.h"
#include "multiboot.h"
#include "module.h"
#include "vga.h"
#include "user.h"
#include "string.h"
#include "swap.h"

/* External symbol defined in linker script */
extern uint32_t _kernel_end;

/* 32-bit kernel: use RAM below the 3GB line. The higher-half alias at
 * 0xC0000000.. requires kernel virtual space, so physical RAM must stay
 * below 0xC0000000; the frame bitmap and page tables stay a few hundred
 * KB. QEMU pc machines top out around 3GB for a 32-bit guest anyway. */
#define MM_MAX_RAM_MB 3072

/* Physical frame bitmap. It lives in kernel BSS instead of after
 * _kernel_end: QEMU places Multiboot -initrd modules right after the
 * kernel image, and an on-the-fly bitmap there overwrote the first
 * bytes of the module (ELF magic included). */
#define MM_MAX_PAGES ((MM_MAX_RAM_MB * 1024u * 1024u) / PAGE_SIZE)
static uint32_t bitmap_storage[(MM_MAX_PAGES + 31) / 32];
static uint32_t* bitmap = bitmap_storage;
static uint32_t  total_pages = 0;

static bool_t bitmap_test(uint32_t frame);
static void   bitmap_clear(uint32_t frame);
static uint32_t free_pages;

/* Per-frame reference counts, used by copy-on-write fork. A frame is
 * physically freed only when its count reaches zero. */
static uint8_t frame_refs[MM_MAX_PAGES];

void mm_page_ref_inc(uint32_t phys) {
    uint32_t pfn = phys >> PAGE_SHIFT;
    if (pfn >= total_pages) return;
    if (frame_refs[pfn] < 255) frame_refs[pfn]++;
}

uint32_t mm_page_ref(uint32_t phys) {
    uint32_t pfn = phys >> PAGE_SHIFT;
    return pfn < total_pages ? frame_refs[pfn] : 0;
}

static void page_unref(uint32_t pfn) {
    if (pfn >= total_pages) return;
    if (frame_refs[pfn] > 1) { frame_refs[pfn]--; return; }
    frame_refs[pfn] = 0;
    if (bitmap_test(pfn)) {
        bitmap_clear(pfn);
        free_pages++;
    }
}
static uint32_t  free_pages = 0;
static uint32_t  mmap_region_count = 0;
static uint32_t  reported_mem_upper_kb = 0;  /* loader-reported RAM above 1MB */

/* Page directory (must be page-aligned) */
static uint32_t* page_directory __attribute__((aligned(PAGE_SIZE))) = NULL;
static uint32_t  page_dir_phys = 0;

static void bitmap_set(uint32_t frame) {
    uint32_t idx = frame / 32;
    uint32_t bit = frame % 32;
    bitmap[idx] |= (1u << bit);
}

static void bitmap_clear(uint32_t frame) {
    uint32_t idx = frame / 32;
    uint32_t bit = frame % 32;
    bitmap[idx] &= ~(1u << bit);
}

static bool_t bitmap_test(uint32_t frame) {
    uint32_t idx = frame / 32;
    uint32_t bit = frame % 32;
    return (bitmap[idx] & (1u << bit)) != 0;
}

/* Number of 32-bit words the bitmap needs for total_pages frames */
static uint32_t bitmap_words(void) {
    return (total_pages + 31) / 32;
}

static uint32_t bitmap_find_first_free(void) {
    uint32_t words = bitmap_words();
    for (uint32_t i = 0; i < words; i++) {
        if (bitmap[i] != 0xFFFFFFFF) {
            for (uint32_t j = 0; j < 32; j++) {
                uint32_t frame = i * 32 + j;
                if (frame >= total_pages) return (uint32_t)-1;
                if (!(bitmap[i] & (1u << j))) {
                    return frame;
                }
            }
        }
    }
    return (uint32_t)-1;
}

void mm_init(const multiboot_info_t* mb, uint32_t kernel_end) {
    const uint64_t ram_cap = (uint64_t)MM_MAX_RAM_MB * 1024 * 1024;
    if (mb && (mb->flags & MULTIBOOT_FLAG_MEM)) reported_mem_upper_kb = mb->mem_upper;

    /* Pass 1: determine RAM top. Prefer the BIOS memory map (E820 via
     * multiboot); fall back to mem_upper when the loader provided none
     * (e.g. the ISO boot path passes no multiboot info). */
    uint64_t ram_top = 0;
    if (mb && (mb->flags & MULTIBOOT_FLAG_MMAP)) {
        uint32_t p = mb->mmap_addr;
        uint32_t end = mb->mmap_addr + mb->mmap_length;
        while (p + 4 <= end) {
            const multiboot_mmap_entry_t* e = (const multiboot_mmap_entry_t*)p;
            if (e->type == 1) {
                uint64_t e_end = e->base_addr + e->length;
                if (e_end > ram_cap) e_end = ram_cap;
                if (e->base_addr < ram_cap && e_end > ram_top) ram_top = e_end;
                mmap_region_count++;
            }
            p += e->size + 4;
        }
    }
    if (ram_top == 0) {
        uint32_t mem_upper_kb = 0;
        if (mb && (mb->flags & MULTIBOOT_FLAG_MEM)) mem_upper_kb = mb->mem_upper;
        if (mem_upper_kb == 0) mem_upper_kb = 32768;  /* sane default: 32MB */
        ram_top = ((uint64_t)mem_upper_kb + 1024) * 1024;  /* + first MB */
        if (ram_top > ram_cap) ram_top = ram_cap;
    }

    total_pages = (uint32_t)(ram_top / PAGE_SIZE);

    /* Reserve kernel area (the static bitmap is part of the kernel BSS). */
    uint32_t reserved_pages = (kernel_end + PAGE_SIZE - 1) / PAGE_SIZE;

    /* Initialize bitmap: everything used, then free only the frames
     * that the memory map reports as usable RAM. This naturally keeps
     * the sub-1MB legacy area, BIOS/EBDA holes and mmap holes reserved. */
    for (uint32_t i = 0; i < bitmap_words(); i++) {
        bitmap[i] = 0xFFFFFFFF;
    }

    free_pages = 0;
    if (mb && (mb->flags & MULTIBOOT_FLAG_MMAP)) {
        uint32_t p = mb->mmap_addr;
        uint32_t end = mb->mmap_addr + mb->mmap_length;
        while (p + 4 <= end) {
            const multiboot_mmap_entry_t* e = (const multiboot_mmap_entry_t*)p;
            if (e->type == 1) {
                uint64_t e_end = e->base_addr + e->length;
                if (e_end > ram_cap) e_end = ram_cap;
                uint32_t first = (uint32_t)((e->base_addr + PAGE_SIZE - 1) / PAGE_SIZE);
                uint32_t last  = (uint32_t)(e_end / PAGE_SIZE);
                if (first < reserved_pages) first = reserved_pages;
                if (last > total_pages) last = total_pages;
                for (uint32_t f = first; f < last; f++) {
                    bitmap_clear(f);
                    free_pages++;
                }
            }
            p += e->size + 4;
        }
    } else {
        /* No memory map: treat everything above the reserved area as usable */
        for (uint32_t f = reserved_pages; f < total_pages; f++) {
            bitmap_clear(f);
            free_pages++;
        }
    }

    /* Keep Multiboot module images away from the page-table/heap allocator.
     * modules_init() ran before mm_init() (paging off, direct RAM access). */
    for (uint32_t i = 0; i < modules_count(); i++) {
        uint32_t s = 0, e = 0;
        if (modules_get(i, &s, &e)) {
            (void)mm_reserve_range(s, e);
        }
    }

    /* User pages are allocated on demand from the general frame pool and
     * mapped at arbitrary physical addresses, so no physical window is
     * reserved anymore. */

    /* Allocate page directory */
    page_directory = (uint32_t*)mm_alloc_page();
    if (!page_directory) return;
    page_dir_phys = (uint32_t)page_directory;
    for (uint32_t i = 0; i < 1024; i++) page_directory[i] = 0;

    /* Identity-map ALL RAM below ram_top. Runs with paging still off,
     * so touching physical addresses directly is safe. Page tables are
     * allocated from the bitmap allocator itself: frames are handed out
     * in ascending order starting right after the kernel, so every new
     * page table lies inside an already-mapped range (the first tables
     * cover the low 4MB where all subsequent tables are allocated) and
     * the bootstrap needs no temporary mappings. This closes the old
     * allocator/paging mismatch where frames above 4MB were handed out
     * while still unmapped. */
    for (uint32_t pfn = 0; pfn < total_pages; pfn++) {
        uint32_t pde = pfn >> 10;
        uint32_t* pt;
        if (!(page_directory[pde] & PDE_PRESENT)) {
            pt = (uint32_t*)mm_alloc_page();
            if (!pt) return;  /* ran out of frames while bootstrapping */
            for (uint32_t i = 0; i < 1024; i++) pt[i] = 0;
            page_directory[pde] = (uint32_t)pt | PAGE_KERNEL;
        } else {
            pt = (uint32_t*)(page_directory[pde] & PAGE_MASK);
        }
        pt[pfn & 0x3FF] = (pfn * PAGE_SIZE) | PAGE_KERNEL;
    }

    /* Higher-half alias: 0xC0000000 + phys maps to the same physical
     * pages, so kernel code/data linked at 0xC0100000+ stays reachable
     * after switching to this page directory. Only the first 16MB of
     * physical memory needs an alias (kernel image + BSS); leaving the
     * rest of the high window unmapped lets the kernel heap pick a free
     * 16MB window even when the machine has 1GB or more of RAM. */
    for (uint32_t pde = 0; pde < 4; pde++) {
        if (!(page_directory[pde] & PDE_PRESENT)) continue;
        page_directory[KERNEL_VBASE >> 22 | pde] = page_directory[pde];
    }
}

void mm_enable_paging(void) {
    /* Load page directory */
    __asm__ volatile ("mov %0, %%cr3" : : "r"(page_dir_phys));

    /* Enable paging and write-protect */
    uint32_t cr0;
    __asm__ volatile ("mov %%cr0, %0" : "=r"(cr0));
    cr0 |= 0x80000000;  /* Set PG bit */
    cr0 |= 0x00010000;  /* Set WP bit */
    __asm__ volatile ("mov %0, %%cr0" : : "r"(cr0));

    /* SSE/SSE2 support: glibc's libc.so.6 uses SSE2 in its string/byte
     * routines (first movd/pxor in memchr raising #UD otherwise). Clear
     * CR0.EM/TS, set CR0.MP, and enable CR4.OSFXSR + OSXMMEXCPT. */
    {
        uint32_t c0;
        __asm__ volatile ("mov %%cr0, %0" : "=r"(c0));
        c0 &= ~0xCu;        /* EM = bit2, TS = bit3 */
        c0 |= 0x2u;         /* MP = bit1 */
        __asm__ volatile ("mov %0, %%cr0" : : "r"(c0));
        uint32_t c4;
        __asm__ volatile ("mov %%cr4, %0" : "=r"(c4));
        c4 |= (1u << 9) | (1u << 10);
        __asm__ volatile ("mov %0, %%cr4" : : "r"(c4));
    }

    /* SMEP (CR4 bit20) when the CPU advertises it: the kernel must never
     * execute code from user pages. Guard the CPUID leaf-7 check. */
    uint32_t max_leaf = 0, ebx7 = 0;
    __asm__ volatile ("push %%ebx; xor %%ecx, %%ecx; cpuid; pop %%ebx"
                      : "=a"(max_leaf) : "a"(0) : "ecx", "edx", "memory");
    if (max_leaf >= 7) {
        __asm__ volatile ("push %%ebx; xor %%ecx, %%ecx; mov $7, %%eax; cpuid; "
                          "mov %%ebx, %0; pop %%ebx"
                          : "=m"(ebx7) : "a"(7) : "ecx", "edx", "memory");
        if (ebx7 & (1u << 7)) {
            uint32_t cr4;
            __asm__ volatile ("mov %%cr4, %0" : "=r"(cr4));
            cr4 |= (1u << 20);
            __asm__ volatile ("mov %0, %%cr4" : : "r"(cr4));
        }
    }
}

void* mm_alloc_page(void) {
    uint32_t frame = bitmap_find_first_free();
    if (frame == (uint32_t)-1) return NULL;

    bitmap_set(frame);
    frame_refs[frame] = 1;
    free_pages--;
    return (void*)(frame * PAGE_SIZE);
}

void mm_free_page(void* addr) {
    uint32_t frame = (uint32_t)addr / PAGE_SIZE;
    if (frame < total_pages) page_unref(frame);
}

uint32_t mm_get_total_pages(void) { return total_pages; }
uint32_t mm_get_free_pages(void)  { return free_pages; }
uint32_t mm_get_used_pages(void)  { return total_pages - free_pages; }
uint32_t mm_get_mmap_regions(void) { return mmap_region_count; }
uint32_t mm_get_mem_upper_kb(void) { return reported_mem_upper_kb; }

void* mm_alloc_pages(uint32_t count) {
    if (count == 0 || count > total_pages || free_pages < count) return NULL;
    /* Find contiguous free pages */
    for (uint32_t start = 0; start + count <= total_pages; start++) {
        bool_t found = true;
        for (uint32_t i = 0; i < count; i++) {
            if (bitmap_test(start + i)) {
                found = false;
                start += i; /* Skip ahead */
                break;
            }
        }
        if (found) {
            for (uint32_t i = 0; i < count; i++) {
                bitmap_set(start + i);
                frame_refs[start + i] = 1;
            }
            free_pages -= count;
            return (void*)(start * PAGE_SIZE);
        }
    }
    return NULL;
}

void mm_free_pages(void* addr, uint32_t count) {
    uint32_t frame = (uint32_t)addr / PAGE_SIZE;
    if (count == 0) return;
    if ((uint32_t)addr & (PAGE_SIZE - 1)) return;  /* must be page-aligned */
    if (frame >= total_pages || frame + count > total_pages) return;
    for (uint32_t i = 0; i < count; i++) page_unref(frame + i);
}

bool_t mm_map_page(uint32_t phys, uint32_t virt, uint32_t flags) {
    uint32_t pd_index = virt >> 22;
    uint32_t pt_index = (virt >> 12) & 0x3FF;

    /* Get or create page table */
    uint32_t* pt;
    if (!(page_directory[pd_index] & PDE_PRESENT)) {
        pt = (uint32_t*)mm_alloc_page();
        if (!pt) return false;
        for (uint32_t i = 0; i < 1024; i++) pt[i] = 0;
        page_directory[pd_index] = (uint32_t)pt | PAGE_KERNEL;
    } else {
        pt = (uint32_t*)(page_directory[pd_index] & PAGE_MASK);
    }

    if (pt[pt_index] & PTE_PRESENT) return false;  /* already mapped */

    pt[pt_index] = (phys & PAGE_MASK) | (flags & 0xFFF) | PTE_PRESENT;

    /* Flush TLB entry */
    __asm__ volatile ("invlpg (%0)" : : "r"(virt) : "memory");
    return true;
}

void mm_unmap_page(uint32_t virt) {
    uint32_t pd_index = virt >> 22;
    uint32_t pt_index = (virt >> 12) & 0x3FF;

    if (page_directory[pd_index] & PDE_PRESENT) {
        uint32_t* pt = (uint32_t*)(page_directory[pd_index] & PAGE_MASK);
        pt[pt_index] = 0;
        __asm__ volatile ("invlpg (%0)" : : "r"(virt) : "memory");
    }
}

uint32_t mm_virt_to_phys(uint32_t virt) {
    uint32_t pd_index = virt >> 22;
    uint32_t pt_index = (virt >> 12) & 0x3FF;

    if (!(page_directory[pd_index] & PDE_PRESENT)) return 0;

    uint32_t* pt = (uint32_t*)(page_directory[pd_index] & PAGE_MASK);
    if (!(pt[pt_index] & PTE_PRESENT)) return 0;

    return (pt[pt_index] & PAGE_MASK) + (virt & 0xFFF);
}

uint32_t mm_get_page_directory(void) {
    return page_dir_phys;
}

bool_t mm_reserve_range(uint32_t start, uint32_t end) {
    if (end <= start) return false;

    uint32_t first = start / PAGE_SIZE;
    uint32_t last  = (end - 1) / PAGE_SIZE + 1;  /* overflow-safe page round-up */
    if (first >= total_pages || last > total_pages) return false;

    /* All-or-nothing: never leave a half-reserved range behind. */
    for (uint32_t f = first; f < last; f++) {
        if (bitmap_test(f)) return false;
    }
    for (uint32_t f = first; f < last; f++) {
        bitmap_set(f);
        free_pages--;
    }
    return true;
}

bool_t mm_user_map_range(uint32_t start, uint32_t end) {
    if (end <= start) return false;

    uint32_t first = start / PAGE_SIZE;
    uint32_t last  = (end - 1) / PAGE_SIZE + 1;
    if (first >= total_pages || last > total_pages) return false;

    /* Everything in this range is part of the all-RAM identity map,
     * so the page tables already exist; only the U/S bits change. */
    for (uint32_t pfn = first; pfn < last; pfn++) {
        uint32_t pde = pfn >> 10;
        if (!(page_directory[pde] & PDE_PRESENT)) return false;
        uint32_t* pt = (uint32_t*)(page_directory[pde] & PAGE_MASK);
        if (!(pt[pfn & 0x3FF] & PTE_PRESENT)) return false;
        page_directory[pde] |= PDE_USER;
        pt[pfn & 0x3FF] |= PTE_USER;
    }

    /* One CR3 reload flushes every changed entry (cheaper and less
     * error-prone than 2048 invlpg instructions). */
    __asm__ volatile ("mov %0, %%cr3" : : "r"(page_dir_phys) : "memory");
    return true;
}

/* ---- per-process user address spaces ---- */

static uint32_t* user_pte(uint32_t pd_phys, uint32_t va);

/* Build an empty user page directory. Kernel mappings are shared; the user
 * window PDEs start empty and pages are allocated on demand by
 * mm_user_fault(). The last window page is the read-only sigreturn
 * trampoline so signal delivery has a fixed user-space return path. */
uint32_t mm_create_user_pd(uint32_t tramp_phys) {
    if (!tramp_phys || (tramp_phys & (PAGE_SIZE - 1))) return 0;

    uint32_t* pd = (uint32_t*)mm_alloc_page();
    if (!pd) return 0;
    for (uint32_t i = 0; i < 1024; i++) pd[i] = page_directory[i];

    uint32_t first_pde = USER_BASE >> 22;
    uint32_t last_pde  = (USER_END - 1) >> 22;
    for (uint32_t d = first_pde; d <= last_pde; d++) pd[d] = 0;

    /* Last page: sigreturn trampoline, user-readable but not writable. */
    uint32_t tva = USER_SIGTRAMP;
    uint32_t tpde = tva >> 22;
    uint32_t tpti = (tva >> 12) & 0x3FF;
    uint32_t* tpt = (uint32_t*)mm_alloc_page();
    if (!tpt) { mm_free_user_pd((uint32_t)pd); return 0; }
    for (uint32_t j = 0; j < 1024; j++) tpt[j] = 0;
    pd[tpde] = (uint32_t)tpt | PAGE_KERNEL | PDE_USER;
    tpt[tpti] = tramp_phys | PTE_PRESENT | PTE_USER;

    return (uint32_t)pd;
}

/* Software-only PTE bits (9/10 are available on non-PAE i386): bit 9 marks
 * a page made read-only by mprotect so a later write fault is a real
 * violation instead of a COW fault; bit 10 marks PROT_NONE, which rejects
 * reads as well. */
#define PTE_RO_PROT 0x200u
#define PTE_NONE_PROT 0x400u

/* A non-present user PTE carrying a swap slot: bit1 marks it, bits 12+
 * hold the slot index. Bit1 is also PTE_WRITABLE, so the present bit must
 * be clear first. */
#define PTE_SWAP 0x2u
#define PTE_IS_SWAP(x) (!((x) & PTE_PRESENT) && ((x) & PTE_SWAP))

/* Demand paging: map a fresh zero page for an absent user address, or
 * privatize a COW page on write. The kernel can reach the frame through
 * the identity map, so no user VA/PA relationship is required. */
bool_t mm_user_fault(uint32_t pd_phys, uint32_t va, bool_t write) {
    if (!pd_phys || va < USER_BASE || va >= USER_SIGTRAMP) return false;
    (void)write;

    uint32_t* pd = (uint32_t*)pd_phys;
    uint32_t d = va >> 22;
    if (!(pd[d] & PDE_PRESENT)) {
        uint32_t* pt = (uint32_t*)mm_alloc_page();
        if (!pt) return false;
        for (uint32_t i = 0; i < 1024; i++) pt[i] = 0;
        pd[d] = (uint32_t)pt | PAGE_KERNEL | PDE_USER;
    }
    uint32_t* pte = (uint32_t*)(pd[d] & PAGE_MASK);
    pte = &pte[(va >> 12) & 0x3FF];

    if (PTE_IS_SWAP(*pte)) {
        uint32_t slot = *pte >> PAGE_SHIFT;
        uint32_t frame = (uint32_t)mm_alloc_page();
        if (!frame) return false;
        if (!swap_read_and_free(slot, frame)) {
            mm_free_page((void*)frame);
            return false;
        }
        *pte = frame | PAGE_KERNEL | PTE_USER | PTE_WRITABLE;
        if (mm_get_current_pd() == pd_phys) mm_switch_pd(pd_phys);
        return true;
    }

    if (!(*pte & PTE_PRESENT)) {
        uint32_t frame = (uint32_t)mm_alloc_page();
        if (!frame) return false;
        memset((void*)frame, 0, PAGE_SIZE);
        *pte = frame | PAGE_KERNEL | PTE_USER | PTE_WRITABLE;
        if (mm_get_current_pd() == pd_phys) mm_switch_pd(pd_phys);
        return true;
    }
    if (*pte & PTE_NONE_PROT) return false;    /* PROT_NONE: no access at all */
    if (!write || (*pte & PTE_WRITABLE)) return true;
    if (*pte & PTE_RO_PROT) return false;      /* mprotect made it read-only */
    return mm_user_make_writable(pd_phys, va);
}

/* Evict one unshared present page: write it to swap, replace the PTE with
 * the slot marker, and return the frame to the allocator. */
bool_t mm_user_swap_out(uint32_t pd_phys, uint32_t va) {
    if (!swap_enabled() || !pd_phys ||
        va < USER_BASE || va >= USER_SIGTRAMP) return false;
    uint32_t* pte = user_pte(pd_phys, va);
    if (!pte || !(*pte & PTE_PRESENT)) return false;

    uint32_t phys = *pte & PAGE_MASK;
    if (mm_page_ref(phys) > 1) return false;   /* COW-shared pages stay */

    uint32_t slot = 0;
    if (!swap_alloc_and_write(phys, &slot)) return false;

    *pte = (slot << PAGE_SHIFT) | PTE_SWAP;
    page_unref(phys >> PAGE_SHIFT);
    if (mm_get_current_pd() == pd_phys) mm_switch_pd(pd_phys);
    return true;
}

/* Drop every user page (execve image replacement). Page tables stay
 * allocated and are reused by later faults. */
void mm_user_reset_pages(uint32_t pd_phys) {
    if (!pd_phys) return;
    for (uint32_t va = USER_BASE; va < USER_SIGTRAMP; va += PAGE_SIZE) {
        uint32_t* pte = user_pte(pd_phys, va);
        if (!pte) continue;
        if (!(*pte & PTE_PRESENT) && (*pte & PTE_SWAP)) {
            swap_free_slot(*pte >> PAGE_SHIFT);
            *pte = 0;
            continue;
        }
        if (!(*pte & PTE_PRESENT)) continue;
        page_unref((*pte & PAGE_MASK) >> PAGE_SHIFT);
        *pte = 0;
    }
    if (mm_get_current_pd() == pd_phys) mm_switch_pd(pd_phys);
}

void mm_free_user_pd(uint32_t pd_phys) {
    if (!pd_phys || pd_phys == page_dir_phys) return;
    uint32_t* pd = (uint32_t*)pd_phys;
    uint32_t first_pde = USER_BASE >> 22;
    uint32_t last_pde  = (USER_END - 1) >> 22;
    for (uint32_t d = first_pde; d <= last_pde; d++) {
        if (pd[d] & PDE_PRESENT) mm_free_page((void*)(pd[d] & PAGE_MASK));
    }
    mm_free_page(pd);
}

void mm_switch_pd(uint32_t pd_phys) {
    if (!pd_phys) pd_phys = page_dir_phys;
    __asm__ volatile ("mov %0, %%cr3" : : "r"(pd_phys) : "memory");
}

uint32_t mm_get_current_pd(void) {
    uint32_t v;
    __asm__ volatile ("mov %%cr3, %0" : "=r"(v));
    return v & PAGE_MASK;
}

uint32_t mm_clone_user_pd(uint32_t src_pd_phys, uint32_t tramp_phys) {
    if (!src_pd_phys || !tramp_phys) return 0;

    /* A fork cannot share a swap slot: materialize every swapped page in
     * the parent first so the copy below only deals with present frames. */
    for (uint32_t va = USER_BASE; va < USER_SIGTRAMP; va += PAGE_SIZE) {
        uint32_t* pte = user_pte(src_pd_phys, va);
        if (pte && PTE_IS_SWAP(*pte) && !mm_user_fault(src_pd_phys, va, false))
            return 0;
    }

    uint32_t* src = (uint32_t*)src_pd_phys;
    uint32_t* pd = (uint32_t*)mm_alloc_page();
    if (!pd) return 0;
    for (uint32_t i = 0; i < 1024; i++) pd[i] = src[i];

    uint32_t first_pde = USER_BASE >> 22;
    uint32_t last_pde  = (USER_END - 1) >> 22;
    for (uint32_t d = first_pde; d <= last_pde; d++) {
        if (!(src[d] & PDE_PRESENT)) { pd[d] = 0; continue; }
        uint32_t* npt = (uint32_t*)mm_alloc_page();
        if (!npt) { mm_free_user_pd((uint32_t)pd); return 0; }
        uint32_t* spt = (uint32_t*)(src[d] & PAGE_MASK);
        for (uint32_t j = 0; j < 1024; j++) npt[j] = spt[j];
        pd[d] = (uint32_t)npt | (src[d] & ~PAGE_MASK);
    }

    /* Child gets its own read-only sigreturn trampoline page. */
    uint32_t tva = USER_SIGTRAMP;
    uint32_t* tpt = (uint32_t*)(pd[tva >> 22] & PAGE_MASK);
    tpt[(tva >> 12) & 0x3FF] = tramp_phys | PTE_PRESENT | PTE_USER;
    return (uint32_t)pd;
}

/* ---- copy-on-write helpers for the user window ---- */

static uint32_t* user_pte(uint32_t pd_phys, uint32_t va) {
    if (!pd_phys) return NULL;
    uint32_t* pd = (uint32_t*)pd_phys;
    uint32_t pde = pd[va >> 22];
    if (!(pde & PDE_PRESENT)) return NULL;
    uint32_t* pt = (uint32_t*)(pde & PAGE_MASK);
    return &pt[(va >> 12) & 0x3FF];
}

uint32_t mm_user_translate(uint32_t pd_phys, uint32_t va) {
    uint32_t* pte = user_pte(pd_phys, va);
    if (!pte || !(*pte & PTE_PRESENT)) return 0;
    return (*pte & PAGE_MASK) + (va & 0xFFF);
}

bool_t mm_user_make_writable(uint32_t pd_phys, uint32_t va) {
    uint32_t* pte = user_pte(pd_phys, va);
    if (!pte || !(*pte & PTE_PRESENT)) return false;
    if (*pte & (PTE_RO_PROT | PTE_NONE_PROT)) return false;  /* mprotect */
    if (*pte & PTE_WRITABLE) return true;

    uint32_t old = *pte & PAGE_MASK;
    uint32_t flags = *pte & ~PAGE_MASK;
    if (frame_refs[old >> PAGE_SHIFT] > 1) {
        uint32_t fresh = (uint32_t)mm_alloc_page();
        if (!fresh) return false;
        memcpy((void*)fresh, (const void*)old, PAGE_SIZE);
        *pte = fresh | flags | PTE_WRITABLE;
        page_unref(old >> PAGE_SHIFT);
    } else {
        *pte |= PTE_WRITABLE;
    }
    if (mm_get_current_pd() == pd_phys) mm_switch_pd(pd_phys);
    return true;
}

bool_t mm_user_protect(uint32_t pd_phys, uint32_t va, uint32_t len,
                       uint32_t prot) {
    if (!pd_phys || len == 0) return true;
    if (va < USER_BASE || va >= USER_SIGTRAMP) return false;

    uint32_t end = va + len;
    if (end < va || end > USER_SIGTRAMP) end = USER_SIGTRAMP;

    /* Linux PROT_READ/PROT_WRITE/PROT_EXEC bits; PROT_NONE (0) denies both
     * reads and writes, any of the other bits makes the page readable. */
    bool_t none = (prot & 0x7u) == 0;
    bool_t writable = !none && (prot & 0x2u) != 0;

    /* Unlike an mprotect over a populated range, a page that was never
     * touched (or was munmapped) is faulted in first so the requested
     * protection applies to real memory instead of a future default page. */
    for (uint32_t a = va & PAGE_MASK; a < end; a += PAGE_SIZE) {
        uint32_t* pte = user_pte(pd_phys, a);
        if (!pte || (!(*pte & PTE_PRESENT) && !PTE_IS_SWAP(*pte))) {
            if (!mm_user_fault(pd_phys, a, false)) return false;
            pte = user_pte(pd_phys, a);
            if (!pte) return false;
        }
        if (PTE_IS_SWAP(*pte)) {
            if (!mm_user_fault(pd_phys, a, false)) return false;
            pte = user_pte(pd_phys, a);
            if (!pte) return false;
        }
        if (!(*pte & PTE_PRESENT)) return false;

        if (none) {
            *pte &= ~PTE_WRITABLE;
            *pte |= PTE_RO_PROT | PTE_NONE_PROT;
        } else if (writable) {
            *pte &= ~(PTE_RO_PROT | PTE_NONE_PROT);
            if (!mm_user_make_writable(pd_phys, a)) return false;
        } else {
            *pte &= ~PTE_WRITABLE;
            *pte &= ~PTE_NONE_PROT;
            *pte |= PTE_RO_PROT;
        }
    }
    if (mm_get_current_pd() == pd_phys) mm_switch_pd(pd_phys);
    return true;
}

/* Unmap a user range: drop frame references (or swap slots) and clear the
 * PTEs. Returns the number of pages that were mapped there. */
uint32_t mm_user_unmap(uint32_t pd_phys, uint32_t va, uint32_t len) {
    if (!pd_phys || len == 0) return 0;
    if (va < USER_BASE || va >= USER_SIGTRAMP) return 0;

    uint32_t end = va + len;
    if (end < va || end > USER_SIGTRAMP) end = USER_SIGTRAMP;

    uint32_t n = 0;
    for (uint32_t a = va & PAGE_MASK; a < end; a += PAGE_SIZE) {
        uint32_t* pte = user_pte(pd_phys, a);
        if (!pte) continue;
        if (!(*pte & PTE_PRESENT) && (*pte & PTE_SWAP)) {
            swap_free_slot(*pte >> PAGE_SHIFT);
            *pte = 0;
            n++;
        } else if (*pte & PTE_PRESENT) {
            page_unref((*pte & PAGE_MASK) >> PAGE_SHIFT);
            *pte = 0;
            n++;
        }
    }
    if (mm_get_current_pd() == pd_phys) mm_switch_pd(pd_phys);
    return n;
}

void mm_user_write_protect(uint32_t pd_phys) {
    if (!pd_phys) return;
    for (uint32_t va = USER_BASE; va < USER_SIGTRAMP; va += PAGE_SIZE) {
        uint32_t* pte = user_pte(pd_phys, va);
        if (pte && (*pte & PTE_PRESENT)) *pte &= ~PTE_WRITABLE;
    }
    if (mm_get_current_pd() == pd_phys) mm_switch_pd(pd_phys);
}

void mm_user_release_pages(uint32_t pd_phys) {
    if (!pd_phys) return;
    for (uint32_t va = USER_BASE; va < USER_SIGTRAMP; va += PAGE_SIZE) {
        uint32_t* pte = user_pte(pd_phys, va);
        if (!pte) continue;
        if (!(*pte & PTE_PRESENT) && (*pte & PTE_SWAP)) {
            swap_free_slot(*pte >> PAGE_SHIFT);
            continue;
        }
        if (*pte & PTE_PRESENT) page_unref((*pte & PAGE_MASK) >> PAGE_SHIFT);
    }
}

bool_t mm_user_detach_pages(uint32_t pd_phys) {
    if (!pd_phys) return false;
    for (uint32_t va = USER_BASE; va < USER_SIGTRAMP; va += PAGE_SIZE) {
        uint32_t* pte = user_pte(pd_phys, va);
        if (pte && (*pte & PTE_PRESENT) && !(*pte & PTE_WRITABLE)) {
            if (!mm_user_make_writable(pd_phys, va)) return false;
        }
    }
    if (mm_get_current_pd() == pd_phys) mm_switch_pd(pd_phys);
    return true;
}
