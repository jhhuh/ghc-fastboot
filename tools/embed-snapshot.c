/* embed-snapshot: Embed a snapshot file into the 'fastboot' ELF section.
 *
 * Usage: embed-snapshot <binary> <snapshot>
 *
 * Modifies binary in-place:
 * 1. Writes snapshot data at the fastboot section's file offset
 * 2. Updates section header size
 * 3. Updates containing LOAD segment's filesz/memsz
 * 4. Relocates section header table if needed
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <elf.h>

static void die(const char *msg) { fprintf(stderr, "embed-snapshot: %s\n", msg); exit(1); }

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "Usage: %s <binary> <snapshot>\n", argv[0]);
        return 1;
    }

    /* Read snapshot */
    FILE *sf = fopen(argv[2], "rb");
    if (!sf) { perror("open snapshot"); return 1; }
    fseek(sf, 0, SEEK_END);
    size_t snap_size = (size_t)ftell(sf);
    fseek(sf, 0, SEEK_SET);
    uint8_t *snap = malloc(snap_size);
    if (fread(snap, 1, snap_size, sf) != snap_size) die("read snapshot");
    fclose(sf);

    /* Read binary */
    FILE *bf = fopen(argv[1], "rb");
    if (!bf) { perror("open binary"); return 1; }
    fseek(bf, 0, SEEK_END);
    size_t bin_size = (size_t)ftell(bf);
    fseek(bf, 0, SEEK_SET);
    uint8_t *bin = malloc(bin_size + snap_size + 0x10000);  /* extra room */
    if (fread(bin, 1, bin_size, bf) != bin_size) die("read binary");
    fclose(bf);

    Elf64_Ehdr *ehdr = (Elf64_Ehdr *)bin;
    if (memcmp(ehdr->e_ident, ELFMAG, SELFMAG) != 0 || ehdr->e_ident[EI_CLASS] != ELFCLASS64)
        die("not a 64-bit ELF");

    /* Find .shstrtab */
    Elf64_Shdr *shstrtab = (Elf64_Shdr *)(bin + ehdr->e_shoff + ehdr->e_shstrndx * ehdr->e_shentsize);
    char *strtab = (char *)(bin + shstrtab->sh_offset);

    /* Find fastboot section */
    Elf64_Shdr *fb_sh = NULL;
    for (int i = 0; i < ehdr->e_shnum; i++) {
        Elf64_Shdr *sh = (Elf64_Shdr *)(bin + ehdr->e_shoff + i * ehdr->e_shentsize);
        if (strcmp(strtab + sh->sh_name, "fastboot") == 0) {
            fb_sh = sh;
            break;
        }
    }
    if (!fb_sh) die("'fastboot' section not found");

    uint64_t fb_offset = fb_sh->sh_offset;
    fprintf(stderr, "fastboot: offset=0x%lx size=0x%lx addr=0x%lx\n",
            (unsigned long)fb_offset, (unsigned long)fb_sh->sh_size, (unsigned long)fb_sh->sh_addr);
    fprintf(stderr, "snapshot: %zu bytes\n", snap_size);

    /* Page-align snapshot size */
    size_t snap_aligned = (snap_size + 4095) & ~(size_t)4095;

    /* Save section header table (it's usually after the data) */
    size_t sh_table_size = ehdr->e_shnum * ehdr->e_shentsize;
    uint8_t *sh_table = malloc(sh_table_size);
    memcpy(sh_table, bin + ehdr->e_shoff, sh_table_size);

    /* Update section size in saved table */
    size_t fb_idx = ((uint8_t *)fb_sh - bin - ehdr->e_shoff) / ehdr->e_shentsize;
    Elf64_Shdr *fb_saved = (Elf64_Shdr *)(sh_table + fb_idx * ehdr->e_shentsize);
    fb_saved->sh_size = snap_aligned;

    /* Find and update LOAD segment containing fastboot */
    for (int i = 0; i < ehdr->e_phnum; i++) {
        Elf64_Phdr *ph = (Elf64_Phdr *)(bin + ehdr->e_phoff + i * ehdr->e_phentsize);
        if (ph->p_type != PT_LOAD) continue;
        if (fb_sh->sh_addr >= ph->p_vaddr &&
            fb_sh->sh_addr < ph->p_vaddr + ph->p_memsz + 4096) {
            uint64_t new_end = (fb_sh->sh_addr - ph->p_vaddr) + snap_aligned;
            if (new_end > ph->p_filesz) {
                fprintf(stderr, "LOAD segment: filesz 0x%lx -> 0x%lx\n",
                        (unsigned long)ph->p_filesz, (unsigned long)new_end);
                ph->p_filesz = new_end;
            }
            if (new_end > ph->p_memsz) {
                ph->p_memsz = new_end;
            }
            break;
        }
    }

    /* Compute new file size */
    size_t new_data_end = fb_offset + snap_aligned;
    size_t new_shoff = (new_data_end + 7) & ~(size_t)7;
    size_t new_file_size = new_shoff + sh_table_size;

    /* Write snapshot data */
    memcpy(bin + fb_offset, snap, snap_size);
    if (snap_aligned > snap_size)
        memset(bin + fb_offset + snap_size, 0, snap_aligned - snap_size);

    /* Write section header table after data */
    ehdr->e_shoff = new_shoff;
    memcpy(bin + new_shoff, sh_table, sh_table_size);

    /* Write output */
    bf = fopen(argv[1], "wb");
    if (!bf) { perror("write binary"); return 1; }
    if (fwrite(bin, 1, new_file_size, bf) != new_file_size) die("write");
    fclose(bf);

    fprintf(stderr, "Embedded %zu bytes into %s (file: %zu -> %zu)\n",
            snap_size, argv[1], bin_size, new_file_size);

    free(bin); free(snap); free(sh_table);
    return 0;
}
