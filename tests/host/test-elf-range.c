/*
 * Host-side tests for ELF loader range arithmetic.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <assert.h>
#include <stdint.h>
#include <elf-range.h>

#define ELF64_PHDR_SIZE 56
#define PAGE_SIZE 4096UL

/* The loaders' PT_LOAD order rule over n segments given as [start, end) pairs.
 */
static int order_ok(const uintptr_t (*seg)[2], size_t n)
{
    uintptr_t load_end = 0;

    for (size_t i = 0; i < n; i++)
        if (elf_load_order_bad(seg[i][0], seg[i][1], PAGE_SIZE, &load_end))
            return 0;
    return 1;
}

static void test_file_ranges(void)
{
    assert(!elf_file_range_overflows(8, 4, 16));
    assert(elf_file_range_overflows(17, 0, 16));
    assert(elf_file_range_overflows(12, 5, 16));
    assert(elf_file_range_overflows(UINT64_MAX - 1, 8, 16));
}

static void test_address_ranges(void)
{
    uintptr_t end;

    assert(!elf_addr_range_overflows(0x1000, 0x20, &end));
    assert(end == 0x1020);
    assert(elf_addr_range_overflows(UINTPTR_MAX - 7, 8, &end));
    assert(!elf_addr_reloc_overflows(0x1000, -0x100, &end));
    assert(end == 0xf00);
    assert(elf_addr_reloc_overflows(0x80, -0x100, &end));
}

static void test_roundup_and_phdr_table(void)
{
    uintptr_t rounded;
    assert(!elf_roundup_overflows(0x1001, 0x1000, &rounded));
    assert(rounded == 0x2000);
    assert(elf_roundup_overflows(UINTPTR_MAX - 7, 0x1000, &rounded));

    assert(!elf_phdr_table_overflows(64, 2, ELF64_PHDR_SIZE,
                                     64 + 2 * ELF64_PHDR_SIZE));
    assert(elf_phdr_table_overflows(64, 2, ELF64_PHDR_SIZE,
                                    64 + 2 * ELF64_PHDR_SIZE - 1));
    assert(!elf_phdr_table_overflows(64, 2, 4, 72));
    assert(elf_phdr_table_overflows(64, 2, ELF64_PHDR_SIZE, 72));
    assert(elf_phdr_table_overflows(UINT64_MAX - 4, 2, ELF64_PHDR_SIZE,
                                    UINTPTR_MAX));
}

static void test_pt_load_order(void)
{
    static const uintptr_t gap[][2] = {{0x1000, 0x1100}, {0x3000, 0x3080}};
    static const uintptr_t touching[][2] = {{0x1000, 0x2000}, {0x2000, 0x2100}};
    static const uintptr_t shared_page[][2] = {{0x1000, 0x1100},
                                               {0x1800, 0x1900}};
    static const uintptr_t descending[][2] = {{0x3000, 0x3100},
                                              {0x1000, 0x1100}};
    static const uintptr_t end_wraps[][2] = {{UINTPTR_MAX - 0x10,
                                              UINTPTR_MAX - 8}};

    assert(order_ok(gap, 2));
    assert(order_ok(touching, 2));
    assert(!order_ok(shared_page, 2));
    assert(!order_ok(descending, 2));
    assert(!order_ok(end_wraps, 1));
}

int main(void)
{
    test_file_ranges();
    test_address_ranges();
    test_roundup_and_phdr_table();
    test_pt_load_order();
    return 0;
}
