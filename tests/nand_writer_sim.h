/* SPDX-License-Identifier: GPL-3.0-or-later */
/* nand_writer_sim.h - a NAND model for the writer tests: my_write6.c includes it with -DHOST_SIM in place of its MMIO
 * layer, so the real writer source runs against it command by command. It keeps the spare area as the chip does (erase
 * sets it to 0xFF, program only clears bits), saves and loads the whole array between runs, can lose power at any erase
 * or program (SIM_CUT, that operation is left half done), and stops the run with exit code 4 or 5 when an erase or
 * program comes before the erase word, leaves the rootfs area, names a marked block or goes back to an earlier one.
 * SIM_FAULTS="kind:block:page:count,..." (block or page -1 = any, count -1 = always):
 *   nib0..nibf  the page reads right, with this value in C0 bits 7:4
 *   weak   the page programs, reads uncorrectable   flip   one wrong bit, status unchanged
 *   efail  the erase fails, contents unchanged      pfail  this page's program fails, half programmed
 *   tload / terase / tstat  the data, command or status transfer fails
 * SIM_ID ("c8927f7f/..", hex bytes): the answers to READ ID after 8 dummy clocks, the last one from then on; "fail" = the
 * transfer fails. SIM_ID2: the same for READ ID with an address byte; without it the last answer of SIM_ID.
 * "weak" looks as that chip shows it: bits 5:4 = 2, or bits 7:4 = 15 when an answer says 0B 12. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static u32 g_id,g_len,g_arg0,g_arg1,g_arg2,g_arg3;
#define SIM_PAGES (2048u*64u)
#define SIM_RAW 2112u
static unsigned char *sim_page[SIM_PAGES], sim_cache[SIM_RAW];
static u32 sim_a0=0x38u, sim_b0=0x10u, sim_c0, sim_feat=0xffffffffu, sim_word;
static int sim_wel, sim_isword, sim_readerr, sim_enderr, sim_staterr, sim_ops, sim_cut=-1;
static u32 sim_erased, sim_high;
static const unsigned char *sim_src_rd; static unsigned char sim_id[4]; static const char *sim_idq[2]; static int sim_xt;
static const char *sim_out;
volatile u32 *sim_dbg; const volatile u32 *sim_blob; const unsigned char *sim_src;
#define DBGP sim_dbg
#define BLOBP sim_blob
#define SRCP sim_src
static struct { char kind[12]; long block, page, count; } sim_f[32]; static int sim_nf;
static unsigned char *sim_pg(u32 p){
    if(p>=SIM_PAGES){ fprintf(stderr,"page out of range\n"); exit(4); }
    if(!sim_page[p]){ sim_page[p]=malloc(SIM_RAW); memset(sim_page[p],0xff,SIM_RAW); }
    return sim_page[p];
}
static void sim_load(const char *path){
    FILE *f=fopen(path,"rb"); u32 p; if(!f) return;
    while(fread(&p,4,1,f)==1) if(fread(sim_pg(p),1,SIM_RAW,f)!=SIM_RAW) exit(4);
    fclose(f);
}
static int sim_fault(const char *kind, u32 page){
    int i; for(i=0;i<sim_nf;i++) if(!strcmp(sim_f[i].kind,kind) && sim_f[i].count
        && (sim_f[i].block<0 || (sim_f[i].block==(long)(page/64u) && (sim_f[i].page<0 || sim_f[i].page==(long)(page%64u))))) return i+1;
    return 0;
}
static int sim_hit(const char *kind, u32 page){
    int i=sim_fault(kind,page); if(i && sim_f[i-1].count>0) sim_f[i-1].count--; return i;
}
static u32 sim_nib(u32 page){                               /* C0 bits 7:4 from a "nibN" fault, 0 without one */
    int v; char k[8];
    for(v=0;v<16;v++){ snprintf(k,sizeof k,"nib%x",v); if(sim_hit(k,page)) return (u32)v<<4; }
    return 0;
}
static void sim_save(void){
    FILE *f=fopen(sim_out,"wb"); u32 p,i;
    for(p=0;p<SIM_PAGES;p++) if(sim_page[p]){
        for(i=0;i<SIM_RAW && sim_page[p][i]==0xff;i++);
        if(i<SIM_RAW){ fwrite(&p,4,1,f); fwrite(sim_page[p],1,SIM_RAW,f); } }
    fclose(f);
}
static void sim_init(void){
    char *e=getenv("SIM_FAULTS"), *t; const char *c=getenv("SIM_CUT");
    sim_idq[0]=getenv("SIM_ID") ? getenv("SIM_ID") : "c8927f7f";
    sim_idq[1]=getenv("SIM_ID2") ? getenv("SIM_ID2") : strrchr(sim_idq[0],'/') ? strrchr(sim_idq[0],'/')+1 : sim_idq[0];
    sim_xt=strstr(sim_idq[0],"0b12") || strstr(sim_idq[1],"0b12");
    if(c && *c) sim_cut=atoi(c);
    if(e && *e) for(t=strtok(e,",");t;t=strtok(0,",")){
        if(sscanf(t,"%11[^:]:%ld:%ld:%ld",sim_f[sim_nf].kind,&sim_f[sim_nf].block,&sim_f[sim_nf].page,&sim_f[sim_nf].count)!=4) exit(4);
        sim_nf++; }
}
static void sim_readid(int form){                           /* form 0: 8 dummy clocks, 1: an address byte */
    const char *q=sim_idq[form], *n=strchr(q,'/');
    if(n) sim_idq[form]=n+1;
    if(!strncmp(q,"fail",4)){ sim_readerr=1; return; }
    if(sscanf(q,"%2hhx%2hhx%2hhx%2hhx",sim_id,sim_id+1,sim_id+2,sim_id+3)!=4) exit(4);
    sim_src_rd=sim_id;
}
static void mux_sfc_pins(void){} static void set_clock(void){} static void sfc_reset_regs(void){}
static void cdt_write(u32 i,u32 a,u32 b,u32 c,u32 d){ (void)i;(void)a;(void)b;(void)c;(void)d; }
static void sim_prog(u32 page, int half){
    unsigned char *p=sim_pg(page); u32 i;
    for(i=0;i<SIM_RAW;i++) p[i] &= half && (i&1u) ? 0xff : sim_cache[i];
}
static void sim_power(u32 page, int erase){                /* the operation that is running when the power goes */
    if(sim_ops++ != sim_cut) return;
    if(erase){ u32 k; for(k=0;k<32;k++) memset(sim_pg((page&~63u)+k),0xff,SIM_RAW); }
    else sim_prog(page,1);
    sim_save(); printf("CUT\n"); exit(9);
}
static void sim_target(u32 page, const char *what){
    if(page/64u<sim_high){ fprintf(stderr,"FORBIDDEN %s of block %u after block %u\n",what,page/64u,sim_high); exit(5); }
    sim_high=page/64u;
    if(page/64u<80u || page/64u>=1104u){ fprintf(stderr,"%s outside the rootfs partition: %u\n",what,page/64u); exit(4); }
}
static void send_raw(int dir){
    unsigned char *p; u32 k; (void)dir;
    sim_isword=sim_readerr=sim_enderr=0; sim_src_rd=0;
    switch(g_id){
    case 0: sim_c0=0; sim_wel=0; break;
    case 3: sim_feat=g_arg2; break;
    case 4: sim_isword=1; sim_word = g_arg2==0xa0 ? sim_a0 : g_arg2==0xb0 ? sim_b0 : sim_c0;
            if(g_arg2==0xc0 && sim_staterr){ sim_staterr=0; sim_readerr=1; } break;
    case 5: p=sim_pg(g_arg1); memcpy(sim_cache,p,SIM_RAW); sim_c0 &= ~0xF0u;
            if(p[0]!=0xff || p[1]!=0xff || p[2]!=0xff){              /* only a programmed page has faults worth reading */
                if((sim_b0&0x10u) && sim_hit("weak",g_arg1)){ sim_c0|=sim_xt ? 0xF0u : 0x20u; memset(sim_cache,0x5a,2048); }
                sim_c0|=sim_nib(g_arg1);
                if(sim_hit("flip",g_arg1)) sim_cache[100]^=1u; }
            break;
    case 7: sim_src_rd=sim_cache+g_arg0; break;
    case 8: sim_wel=1; break;
    case 2: sim_readid(1); break;
    case 12: sim_readid(0); break;
    case 9: memset(sim_cache,0xff,SIM_RAW); break;
    case 10: sim_target(g_arg1,"program");
             if(!sim_wel || sim_a0){ sim_c0=8; break; } sim_wel=0;
             if(!sim_dbg[172]) { fprintf(stderr,"program before the erase word\n"); exit(4); }
             sim_power(g_arg1,0); sim_c0=0;
             if(sim_hit("tstat",g_arg1)) sim_staterr=1;
             if(sim_hit("pfail",g_arg1)){ sim_prog(g_arg1,1); sim_c0=8; break; }
             sim_prog(g_arg1,0); break;
    case 11: sim_target(g_arg1,"erase"); sim_erased=g_arg1;
             if(!sim_dbg[172]) { fprintf(stderr,"erase before the erase word\n"); exit(4); }
             if(sim_hit("terase",g_arg1)){ sim_enderr=1; break; }
             if(!sim_wel || sim_a0){ sim_c0=4; break; } sim_wel=0;
             if(sim_pg(g_arg1&~63u)[2048]!=0xff){ fprintf(stderr,"erase of marked block %u\n",g_arg1/64u); exit(4); }
             sim_power(g_arg1,1); sim_c0=0;
             if(sim_hit("efail",g_arg1)){ sim_c0=4; break; }
             for(k=0;k<64;k++) memset(sim_pg((g_arg1&~63u)+k),0xff,SIM_RAW);
             break;
    default: fprintf(stderr,"command %u\n",g_id); exit(4);
    }
}
static int clr_end(void){ return sim_enderr ? -1 : 0; }
static int rd(u32 *d,u32 n){ if(sim_readerr) return -1; if(sim_isword){ *d=sim_word; return 0; } if(!sim_src_rd) return -1; memcpy(d,sim_src_rd,n); return 0; }
static int wr(u32 *d){
    if(sim_feat==0xa0) sim_a0=*d&0xff;
    if(sim_feat==0xb0) sim_b0=*d&0xff;
    sim_feat=0xffffffffu; return 0; }
static int wr_bulk(u32 *s,u32 n){ if(sim_hit("tload",sim_erased)) return -1; memcpy(sim_cache+g_arg0,s,n); return 0; }
