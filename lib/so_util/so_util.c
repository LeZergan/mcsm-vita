/* so_util.c -- utils to load and hook .so modules
 *
 * Copyright (C) 2021 Andy Nguyen
 *
 * This software may be modified and distributed under the terms
 * of the MIT license.	See the LICENSE file for details.
 */

#include <vitasdk.h>
#include <kubridge/kubridge.h>

#include <psp2/kernel/clib.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "utils/dialog.h"
#include "so_util.h"
#include "import_index.h"

#ifndef SCE_KERNEL_MEMBLOCK_TYPE_USER_RX
#define SCE_KERNEL_MEMBLOCK_TYPE_USER_RX                 (0x0C20D050)
#endif

typedef struct b_enc {
    union {
        struct __attribute__((__packed__)) {
            int imm24: 24;
            unsigned int l: 1; // Branch with Link flag
            unsigned int enc: 3; // 0b101
            unsigned int cond: 4; // 0b1110
        } bits;
        uint32_t raw;
    };
} b_enc;

typedef struct ldst_enc {
    union {
        struct __attribute__((__packed__)) {
            int imm12: 12;
            unsigned int rt: 4; // Source/Destination register
            unsigned int rn: 4; // Base register
            unsigned int bit20_1: 1; // 0: store to memory, 1: load from memory
            unsigned int w: 1; // 0: no write-back, 1: write address into base
            unsigned int b: 1; // 0: word, 1: byte
            unsigned int u: 1; // 0: subtract offset from base, 1: add to base
            unsigned int p: 1; // 0: post indexing, 1: pre indexing
            unsigned int enc: 3;
            unsigned int cond: 4;
        } bits;
        uint32_t raw;
    };
} ldst_enc;

#define B_RANGE ((1 << 24) - 1)
#define B_OFFSET(x) (x + 8) // branch jumps into addr - 8, so range is biased forward
#define B(PC, DEST) ((b_enc){.bits = {.cond = 0b1110, .enc = 0b101, .l = 0, .imm24 = (((intptr_t)DEST-(intptr_t)PC) / 4) - 2}})
#define LDR_OFFS(RT, RN, IMM) ((ldst_enc){.bits = {.cond = 0b1110, .enc = 0b010, .p = 1, .u = (IMM >= 0), .b = 0, .w = 0, .bit20_1 = 1, .rn = RN, .rt = RT, .imm12 = (IMM >= 0) ? IMM : -IMM}})

#define PATCH_SZ 0x10000 //64 KB-ish arenas
static so_module *head = NULL, *tail = NULL;

so_hook hook_thumb(uintptr_t addr, uintptr_t dst) {
    /* Zero-initialised: the addr==0 path below returns h BY VALUE, and an
     * uninitialised so_hook carries a garbage .addr that SO_CONTINUE would then
     * memcpy over. Callers happen to reject a null symbol first, but this
     * function must not rely on that to be memory-safe. */
    so_hook h = {0};
    sceClibPrintf("THUMB HOOK\n");
    if (addr == 0)
        return h;
    h.thumb_addr = addr;
    addr &= ~1;
    if (addr & 2) {
        uint16_t nop = 0xbf00;
        kuKernelCpuUnrestrictedMemcpy(&h.orig_halfword,(void *)addr,2);
        h.patch_halfword=nop;
        kuKernelCpuUnrestrictedMemcpy((void *)addr, &nop, sizeof(nop));
        addr += 2;
        sceClibPrintf("THUMB UNALIGNED\n");
    }

    h.addr = addr;
    h.patch_instr[0] = 0xf000f8df; // LDR PC, [PC]
    h.patch_instr[1] = dst;
    kuKernelCpuUnrestrictedMemcpy(&h.orig_instr, (void *)addr, sizeof(h.orig_instr));
    kuKernelCpuUnrestrictedMemcpy((void *)addr, h.patch_instr, sizeof(h.patch_instr));

    return h;
}

so_hook hook_arm(uintptr_t addr, uintptr_t dst) {
    so_hook h = {0};                 /* see hook_thumb */
    sceClibPrintf("ARM HOOK\n");
    if (addr == 0)
        return h;
    h.thumb_addr = 0;
    h.addr = addr;
    h.patch_instr[0] = 0xe51ff004; // LDR PC, [PC, #-0x4]
    h.patch_instr[1] = dst;
    kuKernelCpuUnrestrictedMemcpy(&h.orig_instr, (void *)addr, sizeof(h.orig_instr));
    kuKernelCpuUnrestrictedMemcpy((void *)addr, h.patch_instr, sizeof(h.patch_instr));

    return h;
}

so_hook hook_addr(uintptr_t addr, uintptr_t dst) {
    if (addr == 0) {
        so_hook h = {0};             /* see hook_thumb */
        return h;
    }

    if (addr & 1)
        return hook_thumb(addr, dst);
    else
        return hook_arm(addr, dst);
}

/* Cold fallback only. Hot concurrent hooks must use a permanent continuation.
 * Reconstruct all TEN original bytes, including half of a possible 32-bit first
 * Thumb instruction, before entering its original odd address. */
void so_hook_restore(const so_hook *h) {
    if (!h || !h->addr) return;
    kuKernelCpuUnrestrictedMemcpy((void *)h->addr,h->orig_instr,8);
    uintptr_t start=h->thumb_addr?h->thumb_addr&~(uintptr_t)1:h->addr;
    if (start!=h->addr) kuKernelCpuUnrestrictedMemcpy((void *)start,&h->orig_halfword,2);
    kuKernelFlushCaches((void *)start,h->addr-start+8);
}
void so_hook_reapply(const so_hook *h) {
    if (!h || !h->addr) return;
    uintptr_t start=h->thumb_addr?h->thumb_addr&~(uintptr_t)1:h->addr;
    if (start!=h->addr) kuKernelCpuUnrestrictedMemcpy((void *)start,&h->patch_halfword,2);
    kuKernelCpuUnrestrictedMemcpy((void *)h->addr,h->patch_instr,8);
    kuKernelFlushCaches((void *)start,h->addr-start+8);
}

void so_flush_caches(so_module *mod) {
    kuKernelFlushCaches((void *)mod->text_base, mod->text_size);
}

int _so_load(so_module *mod, SceUID so_blockid, void *so_data, uintptr_t load_addr) {
    int res = -1;
    uintptr_t data_addr = 0;
    mod->patch_blockid=mod->text_blockid=-1;
    for(unsigned i=0;i<MAX_DATA_SEG;i++)mod->data_blockid[i]=-1;

    if (memcmp(so_data, ELFMAG, SELFMAG) != 0) {
        res = -1;
        goto err_free_so;
    }

    mod->ehdr = (Elf32_Ehdr *)so_data;
    mod->phdr = (Elf32_Phdr *)((uintptr_t)so_data + mod->ehdr->e_phoff);
    mod->shdr = (Elf32_Shdr *)((uintptr_t)so_data + mod->ehdr->e_shoff);

    mod->shstr = (char *)((uintptr_t)so_data + mod->shdr[mod->ehdr->e_shstrndx].sh_offset);

    for (int i = 0; i < mod->ehdr->e_phnum; i++) {
        if (mod->phdr[i].p_type == PT_LOAD) {
            void *prog_data;
            size_t prog_size;

            if ((mod->phdr[i].p_flags & PF_X) == PF_X) {
                // Allocate arena for code patches, trampolines, etc
                // Sits exactly under the desired allocation space
                mod->patch_size = ALIGN_MEM(PATCH_SZ, mod->phdr[i].p_align);
                SceKernelAllocMemBlockKernelOpt opt;
                memset(&opt, 0, sizeof(SceKernelAllocMemBlockKernelOpt));
                opt.size = sizeof(SceKernelAllocMemBlockKernelOpt);
                opt.attr = 0x1;
                opt.field_C = (SceUInt32)load_addr - mod->patch_size;
                res = mod->patch_blockid = kuKernelAllocMemBlock("rx_block", SCE_KERNEL_MEMBLOCK_TYPE_USER_RX, mod->patch_size, &opt);
                if (res < 0)
                    goto err_free_so;

                res=sceKernelGetMemBlockBase(mod->patch_blockid, (void **) &mod->patch_base);
                if(res<0)goto err_free_so;
                mod->patch_head = mod->patch_base;

                prog_size = ALIGN_MEM(mod->phdr[i].p_memsz, mod->phdr[i].p_align);
                memset(&opt, 0, sizeof(SceKernelAllocMemBlockKernelOpt));
                opt.size = sizeof(SceKernelAllocMemBlockKernelOpt);
                opt.attr = 0x1;
                opt.field_C = (SceUInt32)load_addr;
                res = mod->text_blockid = kuKernelAllocMemBlock("rx_block", SCE_KERNEL_MEMBLOCK_TYPE_USER_RX, prog_size, &opt);
                if (res < 0)
                    goto err_free_so;

                res=sceKernelGetMemBlockBase(mod->text_blockid, &prog_data);
                if(res<0)goto err_free_so;

                mod->phdr[i].p_vaddr += (Elf32_Addr)prog_data;

                mod->text_base = mod->phdr[i].p_vaddr;
                mod->text_size = mod->phdr[i].p_memsz;

                // Use the .text segment padding as a code cave
                // Word-align it to make it simpler for instruction arena allocation
                mod->cave_base = mod->cave_head = (uintptr_t) prog_data + mod->phdr[i].p_memsz;
                mod->cave_base = ALIGN_MEM(mod->cave_base, 0x4);
                mod->cave_head = mod->cave_base;
                mod->cave_size = (uintptr_t)prog_data + prog_size - mod->cave_base;
                sceClibPrintf("code cave: %d bytes (@0x%08X).\n", mod->cave_size, mod->cave_base);

                data_addr = (uintptr_t)prog_data + prog_size;
            } else {
                if (data_addr == 0)
                    goto err_free_so;

                if (mod->n_data >= MAX_DATA_SEG)
                    goto err_free_data;

                uint64_t begin=(uint64_t)mod->text_base+mod->phdr[i].p_vaddr;
                uint64_t end=begin+mod->phdr[i].p_memsz;
                if(begin<data_addr || end>UINT32_MAX || end-data_addr>0x7ffff000u)goto err_free_so;
                prog_size = ALIGN_MEM((size_t)(end-data_addr), mod->phdr[i].p_align);

                SceKernelAllocMemBlockKernelOpt opt;
                memset(&opt, 0, sizeof(SceKernelAllocMemBlockKernelOpt));
                opt.size = sizeof(SceKernelAllocMemBlockKernelOpt);
                opt.attr = 0x1;
                opt.field_C = (SceUInt32)data_addr;
                res = mod->data_blockid[mod->n_data] = kuKernelAllocMemBlock("rw_block", SCE_KERNEL_MEMBLOCK_TYPE_USER_RW, prog_size, &opt);
                if (res < 0)
                    goto err_free_text;

                res=sceKernelGetMemBlockBase(mod->data_blockid[mod->n_data], &prog_data);
                if(res<0)goto err_free_so;
                data_addr = (uintptr_t)prog_data + prog_size;

                mod->phdr[i].p_vaddr += (Elf32_Addr)mod->text_base;

                mod->data_base[mod->n_data] = mod->phdr[i].p_vaddr;
                mod->data_size[mod->n_data] = mod->phdr[i].p_memsz;
                mod->n_data++;
            }

            const uintptr_t payload=mod->phdr[i].p_vaddr;
            const size_t gap=payload-(uintptr_t)prog_data,bytes=mod->phdr[i].p_filesz;
            if(payload<(uintptr_t)prog_data || gap>prog_size || bytes>prog_size-gap)goto err_free_so;
            const void *source=(const char *)so_data+mod->phdr[i].p_offset;
            if(!(mod->phdr[i].p_flags&PF_X)) {
                /* USER_RW segments need neither a shadow zero buffer nor kernel
                 * copies. Clear BSS/padding around the exact initialized range. */
                memset(prog_data,0,gap);
                memcpy((void *)payload,source,bytes);
                memset((void *)(payload+bytes),0,prog_size-gap-bytes);
            } else {
                static const unsigned char zero[4096]={0};
                for(size_t at=bytes;at<prog_size;) {
                    size_t n=prog_size-at;if(n>sizeof(zero))n=sizeof(zero);
                    kuKernelCpuUnrestrictedMemcpy((char *)prog_data+at,zero,n);at+=n;
                }
                kuKernelCpuUnrestrictedMemcpy((void *)payload,source,bytes);
            }
        }
    }

    for (int i = 0; i < mod->ehdr->e_shnum; i++) {
        char *sh_name = mod->shstr + mod->shdr[i].sh_name;
        uintptr_t sh_addr = mod->text_base + mod->shdr[i].sh_addr;
        size_t sh_size = mod->shdr[i].sh_size;
        if (strcmp(sh_name, ".dynamic") == 0) {
            mod->dynamic = (Elf32_Dyn *)sh_addr;
            mod->num_dynamic = sh_size / sizeof(Elf32_Dyn);
        } else if (strcmp(sh_name, ".dynstr") == 0) {
            mod->dynstr = (char *)sh_addr;
        } else if (strcmp(sh_name, ".dynsym") == 0) {
            mod->dynsym = (Elf32_Sym *)sh_addr;
            mod->num_dynsym = sh_size / sizeof(Elf32_Sym);
        } else if (strcmp(sh_name, ".rel.dyn") == 0) {
            mod->reldyn = (Elf32_Rel *)sh_addr;
            mod->num_reldyn = sh_size / sizeof(Elf32_Rel);
        } else if (strcmp(sh_name, ".rel.plt") == 0) {
            mod->relplt = (Elf32_Rel *)sh_addr;
            mod->num_relplt = sh_size / sizeof(Elf32_Rel);
        } else if (strcmp(sh_name, ".init_array") == 0) {
            mod->init_array = (void *)sh_addr;
            mod->num_init_array = sh_size / sizeof(void *);
        } else if (strcmp(sh_name, ".hash") == 0) {
            mod->hash = (void *)sh_addr;
        }
    }

    if (mod->dynamic == NULL ||
        mod->dynstr == NULL ||
        mod->dynsym == NULL ||
        mod->reldyn == NULL ||
        mod->relplt == NULL) {
        res = -2;
        goto err_free_data;
    }

    for (int i = 0; i < mod->num_dynamic; i++) {
        switch (mod->dynamic[i].d_tag) {
            case DT_SONAME:
                mod->soname = mod->dynstr + mod->dynamic[i].d_un.d_ptr;
                break;
            default:
                break;
        }
    }

    sceKernelFreeMemBlock(so_blockid);

    if (!head && !tail) {
        head = mod;
        tail = mod;
    } else {
        tail->next = mod;
        tail = mod;
    }

    return 0;

    err_free_data:
    err_free_text:
    err_free_so:
    for(unsigned i=0;i<MAX_DATA_SEG;i++)if(mod->data_blockid[i]>=0)sceKernelFreeMemBlock(mod->data_blockid[i]);
    if(mod->text_blockid>=0)sceKernelFreeMemBlock(mod->text_blockid);
    if(mod->patch_blockid>=0)sceKernelFreeMemBlock(mod->patch_blockid);
    sceKernelFreeMemBlock(so_blockid);
    return res<0?res:-1;
}

/* Reject truncated tables/segments before the native mapper follows offsets.
 * This port supports little-endian ELF32 ARM shared libraries with one text
 * mapping at virtual zero; the packaged PowerVR libraries use that layout. */
static int so_image_valid(const void *buffer,size_t size) {
    if(!buffer || size<sizeof(Elf32_Ehdr) || size>0x7ffff000u)return 0;
    const Elf32_Ehdr *h=buffer;
    if(memcmp(h->e_ident,ELFMAG,SELFMAG) || h->e_ident[EI_CLASS]!=ELFCLASS32 ||
       h->e_ident[EI_DATA]!=ELFDATA2LSB || h->e_machine!=EM_ARM || h->e_type!=ET_DYN ||
       h->e_phentsize!=sizeof(Elf32_Phdr) || h->e_shentsize!=sizeof(Elf32_Shdr) ||
       !h->e_phnum || !h->e_shnum || h->e_shstrndx>=h->e_shnum ||
       (uint64_t)h->e_phoff+(uint64_t)h->e_phnum*sizeof(Elf32_Phdr)>size ||
       (uint64_t)h->e_shoff+(uint64_t)h->e_shnum*sizeof(Elf32_Shdr)>size)return 0;
    const Elf32_Phdr *ph=(const void *)((const char *)buffer+h->e_phoff);
    unsigned text=0,data=0;
    for(unsigned i=0;i<h->e_phnum;i++)if(ph[i].p_type==PT_LOAD) {
        uint32_t align=ph[i].p_align;
        if(align<4096 || (align&(align-1)) || !ph[i].p_memsz ||
           ph[i].p_filesz>ph[i].p_memsz || (uint64_t)ph[i].p_offset+ph[i].p_filesz>size ||
           (uint64_t)ph[i].p_memsz+align-1>0x7ffff000u)return 0;
        if(ph[i].p_flags&PF_X){if(text++ || ph[i].p_vaddr)return 0;}
        else if(!text || ++data>MAX_DATA_SEG)return 0;
    }
    if(text!=1)return 0;
    const Elf32_Shdr *sh=(const void *)((const char *)buffer+h->e_shoff);
    const Elf32_Shdr *names=&sh[h->e_shstrndx];
    if(names->sh_type!=SHT_STRTAB || (uint64_t)names->sh_offset+names->sh_size>size)return 0;
    const char *strings=(const char *)buffer+names->sh_offset;
    const Elf32_Shdr *dynsym=NULL,*dynstr=NULL;
    for(unsigned i=0;i<h->e_shnum;i++) {
        if(sh[i].sh_name>=names->sh_size || !memchr(strings+sh[i].sh_name,0,names->sh_size-sh[i].sh_name) ||
           (sh[i].sh_type!=SHT_NOBITS && (uint64_t)sh[i].sh_offset+sh[i].sh_size>size))return 0;
        if (sh[i].sh_flags&SHF_ALLOC) {
            int mapped=0;
            for(unsigned j=0;j<h->e_phnum;j++) if(ph[j].p_type==PT_LOAD &&
                sh[i].sh_addr>=ph[j].p_vaddr && sh[i].sh_size<=ph[j].p_memsz &&
                sh[i].sh_addr-ph[j].p_vaddr<=ph[j].p_memsz-sh[i].sh_size) {
                if (sh[i].sh_type!=SHT_NOBITS &&
                    ((uint64_t)sh[i].sh_addr-ph[j].p_vaddr+sh[i].sh_size>ph[j].p_filesz ||
                     (uint64_t)ph[j].p_offset+sh[i].sh_addr-ph[j].p_vaddr!=sh[i].sh_offset))return 0;
                mapped=1;break;
            }
            if (!mapped) return 0;
        }
        const char *name=strings+sh[i].sh_name;
        if(!strcmp(name,".dynsym")) dynsym=&sh[i];
        if(!strcmp(name,".dynstr")) dynstr=&sh[i];
    }
    if(!dynsym || !dynstr || dynsym->sh_type!=SHT_DYNSYM || dynstr->sh_type!=SHT_STRTAB ||
       !(dynsym->sh_flags&SHF_ALLOC) || !(dynstr->sh_flags&SHF_ALLOC) ||
       dynsym->sh_offset%4 || !dynstr->sh_size || dynsym->sh_size%sizeof(Elf32_Sym)) return 0;
    const Elf32_Sym *symbols=(const void *)((const char *)buffer+dynsym->sh_offset);
    const char *symbol_names=(const char *)buffer+dynstr->sh_offset;
    unsigned symbol_count=dynsym->sh_size/sizeof(*symbols);
    for(unsigned i=0;i<symbol_count;i++) if(symbols[i].st_name>=dynstr->sh_size ||
        !memchr(symbol_names+symbols[i].st_name,0,dynstr->sh_size-symbols[i].st_name))return 0;
    for(unsigned i=0;i<h->e_shnum;i++) {
        const char *name=strings+sh[i].sh_name;
        if(!strcmp(name,".hash")) {
            if(sh[i].sh_type!=SHT_HASH || !(sh[i].sh_flags&SHF_ALLOC) ||
               sh[i].sh_offset%4 || sh[i].sh_size<8)return 0;
            const uint32_t *hash=(const void *)((const char *)buffer+sh[i].sh_offset);
            uint64_t words=2u+(uint64_t)hash[0]+hash[1];
            if(!hash[0] || hash[1]!=symbol_count || words*4>sh[i].sh_size)return 0;
            for(uint64_t j=2;j<words;j++) if(hash[j]>=symbol_count)return 0;
        } else if(!strcmp(name,".rel.dyn") || !strcmp(name,".rel.plt")) {
            if(sh[i].sh_type!=SHT_REL || !(sh[i].sh_flags&SHF_ALLOC) ||
               sh[i].sh_offset%4 || sh[i].sh_size%sizeof(Elf32_Rel))return 0;
            const Elf32_Rel *rel=(const void *)((const char *)buffer+sh[i].sh_offset);
            for(unsigned k=0;k<sh[i].sh_size/sizeof(*rel);k++) {
                if(ELF32_R_SYM(rel[k].r_info)>=symbol_count)return 0;
                int mapped=0;
                for(unsigned j=0;j<h->e_phnum;j++) if(ph[j].p_type==PT_LOAD &&
                    ph[j].p_memsz>=4 && rel[k].r_offset>=ph[j].p_vaddr &&
                    rel[k].r_offset-ph[j].p_vaddr<=ph[j].p_memsz-4) {mapped=1;break;}
                if(!mapped)return 0;
            }
        } else if(!strcmp(name,".dynamic")) {
            if(sh[i].sh_type!=SHT_DYNAMIC || !(sh[i].sh_flags&SHF_ALLOC) ||
               sh[i].sh_offset%4 || sh[i].sh_size%sizeof(Elf32_Dyn))return 0;
            const Elf32_Dyn *dyn=(const void *)((const char *)buffer+sh[i].sh_offset);
            for(unsigned k=0;k<sh[i].sh_size/sizeof(*dyn);k++) if(dyn[k].d_tag==DT_NEEDED || dyn[k].d_tag==DT_SONAME) {
                unsigned at=dyn[k].d_un.d_val;
                if(at>=dynstr->sh_size || !memchr(symbol_names+at,0,dynstr->sh_size-at))return 0;
            }
        } else if(!strcmp(name,".init_array") &&
                  (!(sh[i].sh_flags&SHF_ALLOC) || sh[i].sh_type==SHT_NOBITS || sh[i].sh_size%4))return 0;
    }
    return 1;
}

int so_mem_load(so_module *mod, void *buffer, size_t so_size, uintptr_t load_addr) {
    if(!mod || !so_image_valid(buffer,so_size))return -1;
    memset(mod,0,sizeof(*mod));
    SceUID block=sceKernelAllocMemBlock("so block",SCE_KERNEL_MEMBLOCK_TYPE_USER_RW,(so_size+0xfff)&~0xfff,NULL);
    if(block<0)return block;
    void *data=NULL;int rc=sceKernelGetMemBlockBase(block,&data);
    if(rc<0){sceKernelFreeMemBlock(block);return rc;}
    memcpy(data,buffer,so_size);
    return _so_load(mod,block,data,load_addr);
}

/* A zero requested length means the remainder of a standalone file. Pack
 * callers pass the exact indexed length; no read can escape that slice. */
int so_file_load_range(so_module *mod,const char *filename,uint32_t offset,size_t length,uintptr_t load_addr) {
    if(!mod || !filename)return -1;
    memset(mod,0,sizeof(*mod));
    SceUID fd=sceIoOpen(filename,SCE_O_RDONLY,0);if(fd<0)return fd;
    SceOff end=sceIoLseek(fd,0,SCE_SEEK_END);
    if(end<0 || (uint64_t)offset>=(uint64_t)end){sceIoClose(fd);return -1;}
    uint64_t size=length?length:(uint64_t)end-offset;
    if(size<sizeof(Elf32_Ehdr) || size>0x7ffff000u || size>(uint64_t)end-offset ||
       sceIoLseek(fd,offset,SCE_SEEK_SET)!=offset){sceIoClose(fd);return -1;}
    SceUID block=sceKernelAllocMemBlock("so block",SCE_KERNEL_MEMBLOCK_TYPE_USER_RW,((size_t)size+0xfff)&~0xfff,NULL);
    if(block<0){sceIoClose(fd);return block;}
    void *data=NULL;int rc=sceKernelGetMemBlockBase(block,&data);
    if(rc<0){sceIoClose(fd);sceKernelFreeMemBlock(block);return rc;}
    size_t done=0;
    while(done<size) {
        size_t n=size-done;if(n>1024*1024)n=1024*1024;
        int got=sceIoRead(fd,(char *)data+done,n);
        if(got<=0){sceIoClose(fd);sceKernelFreeMemBlock(block);return got<0?got:-1;}
        done+=(size_t)got;
    }
    rc=sceIoClose(fd);
    if(rc<0 || !so_image_valid(data,(size_t)size)){sceKernelFreeMemBlock(block);return rc<0?rc:-1;}
    return _so_load(mod,block,data,load_addr);
}
int so_file_load(so_module *mod,const char *filename,uintptr_t load_addr) {
    return so_file_load_range(mod,filename,0,0,load_addr);
}

/* PERF: a relocation into a USER_RW data segment (GOT / .data.rel.ro — ~99% of a
 * C++ .so's relocs) is directly writable from user mode, so store it in place and
 * skip the kubridge kernel round-trip. Only relocs that land in the RX text block
 * need kuKernelCpuUnrestrictedMemcpy. Defaulting to the kernel copy means a wrong
 * range guess degrades to "slow", never a fault. Per-reloc syscalls were the
 * dominant cost of the ~30s boot; this removes them for the data segments. */
static inline void so_reloc_store(so_module *mod, uintptr_t *ptr, uintptr_t val) {
    uintptr_t p = (uintptr_t)ptr;
    /* Direct store only for a 4-byte-aligned target inside a writable data
     * segment. An unaligned target (rare — e.g. a relocated pointer in a packed
     * struct) falls through to the byte-wise kubridge copy, which is what the
     * original always used and which is alignment-agnostic. */
    if ((p & 3u) == 0u) {
        for (int j = 0; j < mod->n_data; j++) {
            if (p >= mod->data_base[j] && p < mod->data_base[j] + mod->data_size[j]) {
                *ptr = val;
                return;
            }
        }
    }
    kuKernelCpuUnrestrictedMemcpy(ptr, &val, sizeof(uintptr_t));
}

int so_relocate(so_module *mod) {
    uintptr_t val;
    for (int i = 0; i < mod->num_reldyn + mod->num_relplt; i++) {
        Elf32_Rel *rel = i < mod->num_reldyn ? &mod->reldyn[i] : &mod->relplt[i - mod->num_reldyn];
        Elf32_Sym *sym = &mod->dynsym[ELF32_R_SYM(rel->r_info)];
        uintptr_t *ptr = (uintptr_t *)(mod->text_base + rel->r_offset);

        int type = ELF32_R_TYPE(rel->r_info);
        switch (type) {
            case R_ARM_ABS32:
                if (sym->st_shndx != SHN_UNDEF) {
                    val = *ptr + mod->text_base + sym->st_value;
                    so_reloc_store(mod, ptr, val);
                }
                break;
            case R_ARM_RELATIVE:
                val = *ptr + mod->text_base;
                so_reloc_store(mod, ptr, val);
                break;
            case R_ARM_GLOB_DAT:
            case R_ARM_JUMP_SLOT:
            {
                if (sym->st_shndx != SHN_UNDEF) {
                    val = mod->text_base + sym->st_value;
                    so_reloc_store(mod, ptr, val);
                }
                break;
            }
            default:
                fatal_loader_error("Error unknown relocation type %x\n", type);
                break;
        }
    }

    return 0;
}

uintptr_t so_resolve_link(so_module *mod, const char *symbol) {
    for (int i = 0; i < mod->num_dynamic; i++) {
        switch (mod->dynamic[i].d_tag) {
            case DT_NEEDED:
            {
                so_module *curr = head;
                while (curr) {
                    if (curr != mod && strcmp(curr->soname, mod->dynstr + mod->dynamic[i].d_un.d_ptr) == 0) {
                        uintptr_t link = so_symbol(curr, symbol);
                        if (link)
                            return link;
                    }
                    curr = curr->next;
                }

                break;
            }
            default:
                break;
        }
    }

    return 0;
}

void reloc_err(uintptr_t got0)
{
    // Find to which module this missing symbol belongs
    int found = 0;
    so_module *curr = head;
    while (curr && !found) {
        for (int i = 0; i < curr->n_data; i++)
            if (got0 >= curr->data_base[i] && got0-curr->data_base[i] < curr->data_size[i])
                found = 1;

        if (!found)
            curr = curr->next;
    }

    if (curr) {
        // Attempt to find symbol name and then display error
        for (int i = 0; i < curr->num_reldyn + curr->num_relplt; i++) {
            Elf32_Rel *rel = i < curr->num_reldyn ? &curr->reldyn[i] : &curr->relplt[i - curr->num_reldyn];
            Elf32_Sym *sym = &curr->dynsym[ELF32_R_SYM(rel->r_info)];
            uintptr_t *ptr = (uintptr_t *)(curr->text_base + rel->r_offset);

            int type = ELF32_R_TYPE(rel->r_info);
            switch (type) {
                case R_ARM_JUMP_SLOT:
                {
                    if (got0 == (uintptr_t)ptr) {
                        fatal_error("Unknown symbol \"%s\" (%p).\n", curr->dynstr + sym->st_name, (void*)got0);
                    }
                    break;
                }
            }
        }
    }

    // Ooops, this shouldn't have happened.
    fatal_error("Unknown symbol \"???\" (%p).\n", (void*)got0);
}

__attribute__((naked)) void plt0_stub()
{
    register uintptr_t got0 asm("r12");
    reloc_err(got0);
}

int so_resolve(so_module *mod, so_default_dynlib *default_dynlib, int size_default_dynlib, int default_dynlib_only) {
    uintptr_t val;
    unsigned count = size_default_dynlib > 0 ? (unsigned)size_default_dynlib/sizeof(*default_dynlib) : 0;
    so_import_index imports = so_import_index_build(default_dynlib,count);
    for (int i = 0; i < mod->num_reldyn + mod->num_relplt; i++) {
        Elf32_Rel *rel = i < mod->num_reldyn ? &mod->reldyn[i] : &mod->relplt[i - mod->num_reldyn];
        Elf32_Sym *sym = &mod->dynsym[ELF32_R_SYM(rel->r_info)];
        uintptr_t *ptr = (uintptr_t *)(mod->text_base + rel->r_offset);

        int type = ELF32_R_TYPE(rel->r_info);
        switch (type) {
            case R_ARM_ABS32:
            case R_ARM_GLOB_DAT:
            case R_ARM_JUMP_SLOT:
            {
                if (sym->st_shndx == SHN_UNDEF) {
                    int resolved = 0;
                    int native = so_import_index_find(&imports,default_dynlib,count,mod->dynstr+sym->st_name);
                    if (native >= 0) {
                        /* Native table overrides dependencies, including ABS32,
                         * in the existing resolver. Skip a lookup whose result
                         * would be immediately overwritten. */
                        so_reloc_store(mod,ptr,default_dynlib[native].func);
                        resolved = 1;
                    } else if (!default_dynlib_only) {
                        uintptr_t link = so_resolve_link(mod, mod->dynstr + sym->st_name);
                        if (link) {
                            sceClibPrintf("Resolved from dependencies: %s\n", mod->dynstr + sym->st_name);
                            if (type == R_ARM_ABS32) {
                                val = *ptr + link;
                                so_reloc_store(mod, ptr, val);
                            } else {
                                val = link;
                                so_reloc_store(mod, ptr, val);
                            }
                            resolved = 1;
                        }
                    }

                    if (!resolved) {
                        if (type == R_ARM_JUMP_SLOT) {
                            sceClibPrintf("Unresolved import: %s\n", mod->dynstr + sym->st_name);
                            *ptr = (uintptr_t)&plt0_stub;
                        }
                        else {
                            sceClibPrintf("Unresolved import: %s\n", mod->dynstr + sym->st_name);
                        }
                    }
                }

                break;
            }
            default:
                break;
        }
    }

    free(imports.slots);
    return 0;
}

int __ret0() {
    return 0;
}

int so_resolve_with_dummy(so_module *mod, so_default_dynlib *default_dynlib, int size_default_dynlib, int default_dynlib_only) {
    for (int i = 0; i < mod->num_reldyn + mod->num_relplt; i++) {
        Elf32_Rel *rel = i < mod->num_reldyn ? &mod->reldyn[i] : &mod->relplt[i - mod->num_reldyn];
        Elf32_Sym *sym = &mod->dynsym[ELF32_R_SYM(rel->r_info)];
        uintptr_t *ptr = (uintptr_t *)(mod->text_base + rel->r_offset);

        int type = ELF32_R_TYPE(rel->r_info);
        switch (type) {
            case R_ARM_ABS32:
            case R_ARM_GLOB_DAT:
            case R_ARM_JUMP_SLOT:
            {
                if (sym->st_shndx == SHN_UNDEF) {
                    for (int j = 0; j < size_default_dynlib / sizeof(so_default_dynlib); j++) {
                        if (strcmp(mod->dynstr + sym->st_name, default_dynlib[j].symbol) == 0) {
                            *ptr = (uintptr_t) &__ret0;
                            break;
                        }
                    }
                }

                break;
            }
            default:
                break;
        }
    }

    return 0;
}

void so_initialize(so_module *mod) {
    for (int i = 0; i < mod->num_init_array; i++) {
        if (mod->init_array[i] && (int)mod->init_array[i] != -1)
            mod->init_array[i]();
    }
}

uint32_t so_hash(const uint8_t *name) {
    uint64_t h = 0, g;
    while (*name) {
        h = (h << 4) + *name++;
        if ((g = (h & 0xf0000000)) != 0)
            h ^= g >> 24;
        h &= 0x0fffffff;
    }
    return h;
}

static int so_symbol_index(so_module *mod, const char *symbol)
{
    if (mod->hash) {
        uint32_t hash = so_hash((const uint8_t *)symbol);
        uint32_t nbucket = mod->hash[0];
        uint32_t *bucket = &mod->hash[2];
        uint32_t *chain = &bucket[nbucket];
        if (!nbucket) return -1;
        unsigned remaining = mod->num_dynsym;
        for (unsigned i = bucket[hash % nbucket]; i && remaining--; i = chain[i]) {
            if (i >= (unsigned)mod->num_dynsym) return -1;
            if (mod->dynsym[i].st_shndx == SHN_UNDEF)
                continue;
            if (mod->dynsym[i].st_info != SHN_UNDEF && strcmp(mod->dynstr + mod->dynsym[i].st_name, symbol) == 0)
                return i;
        }
        /* A valid SysV hash table already indexes every dynamic symbol. A miss
         * is a miss. Scanning the entire engine afterwards made every absent
         * dependency export cost tens of thousands of extra strcmp calls. */
        return -1;
    }

    for (int i = 0; i < mod->num_dynsym; i++) {
        if (mod->dynsym[i].st_shndx == SHN_UNDEF)
            continue;
        if (mod->dynsym[i].st_info != SHN_UNDEF && strcmp(mod->dynstr + mod->dynsym[i].st_name, symbol) == 0)
            return i;
    }

    return -1;
}

/*
 * alloc_arena: allocates space on either patch or cave arenas,
 * range: maximum range from allocation to dst (ignored if NULL)
 * dst: destination address
*/
uintptr_t so_alloc_arena(so_module *so, uintptr_t range, uintptr_t dst, size_t sz) {
    // Is address in range?
#define inrange(lsr, gtr, range) \
		(((uintptr_t)(range) == (uintptr_t)NULL) || ((uintptr_t)(range) >= ((uintptr_t)(gtr) - (uintptr_t)(lsr))))
    // Space left on block
#define blkavail(type) (so->type##_size - (so->type##_head - so->type##_base))

    // keep allocations 4-byte aligned for simplicity
    sz = ALIGN_MEM(sz, 4);

    if (sz <= (blkavail(patch)) && inrange(so->patch_base, dst, range)) {
        so->patch_head += sz;
        return (so->patch_head - sz);
    } else if (sz <= (blkavail(cave)) && inrange(dst, so->cave_base, range)) {
        so->cave_head += sz;
        return (so->cave_head - sz);
    }

    return (uintptr_t)NULL;
}

static void trampoline_ldm(so_module *mod, uint32_t *dst) {
    uint32_t trampoline[1];
    uint32_t funct[20] = {0xFAFAFAFA};
    uint32_t *ptr = funct;

    int cur = 0;
    int baseReg = ((*dst) >> 16) & 0xF;
    int bitMask = (*dst) & 0xFFFF;

    uint32_t stored = (uint32_t) NULL;
    for (int i = 0; i < 16; i++) {
        if (bitMask & (1 << i)) {
            // If the register we're reading the offset from is the same as the one we're writing,
            // delay it to the very end so that the base pointer ins't clobbered
            if (baseReg == i)
                stored = LDR_OFFS(i, baseReg, cur).raw;
            else
                *ptr++ = LDR_OFFS(i, baseReg, cur).raw;
            cur += 4;
        }
    }

    // Perform the delayed load if needed
    if (stored) {
        *ptr++ = stored;
    }

    *ptr++ = (uint32_t) 0xe51ff004; // LDR PC, [PC, -0x4] ; jmp to [dst+0x4]
    *ptr++ = (uint32_t) dst+1; // .dword <...>	; [dst+0x4]

    size_t trampoline_sz =	((uintptr_t)ptr - (uintptr_t)&funct[0]);
    uintptr_t patch_addr = so_alloc_arena(mod, B_RANGE, (uintptr_t) B_OFFSET(dst), trampoline_sz);

    if (!patch_addr) {
        fatal_error("Failed to patch LDMIA at 0x%08X, unable to allocate space.\n", dst);
    }

    // Create sign extended relative address rel_addr
    trampoline[0] = B(dst, patch_addr).raw;

    kuKernelCpuUnrestrictedMemcpy((void*)patch_addr, funct, trampoline_sz);
    kuKernelCpuUnrestrictedMemcpy(dst, trampoline, sizeof(trampoline));
}

uintptr_t so_symbol(so_module *mod, const char *symbol) {
    int index = so_symbol_index(mod, symbol);
    if (index == -1)
        return (uintptr_t) NULL;

    return mod->text_base + mod->dynsym[index].st_value;
}

size_t so_symbol_size(so_module *mod, const char *symbol) {
    int index = so_symbol_index(mod, symbol);
    if (index == -1)
        return 0;

    return mod->dynsym[index].st_size;
}

void so_symbol_fix_ldmia(so_module *mod, const char *symbol) {
    // This is meant to work around crashes due to unaligned accesses (SIGBUS :/) due to certain
    // kernels not having the fault trap enabled, e.g. certain RK3326 Odroid Go Advance clone distros.
    // TODO:: Maybe enable this only with a config flag? maybe with a list of known broken functions?
    // Known to trigger on GM:S's "_Z11Shader_LoadPhjS_" - if it starts happening on other places,
    // might be worth enabling it globally.

    int idx = so_symbol_index(mod, symbol);
    if (idx == -1)
        return;

    uintptr_t st_addr = mod->text_base + mod->dynsym[idx].st_value;
    for (uintptr_t addr = st_addr; addr < st_addr + mod->dynsym[idx].st_size; addr+=4) {
        uint32_t inst = *(uint32_t*)(addr);

        //Is this an LDMIA instruction with a R0-R12 base register?
        if (((inst & 0xFFF00000) == 0xE8900000) && (((inst >> 16) & 0xF) < 13) ) {
            sceClibPrintf("Found possibly misaligned LDMIA on 0x%08X, trying to fix it... (instr: 0x%08X, to 0x%08X)\n", addr, *(uint32_t*)addr, mod->patch_head);
            trampoline_ldm(mod, (uint32_t *) addr);
        }
    }
}
