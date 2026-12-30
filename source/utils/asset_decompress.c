/* Replace only complete raw-DEFLATE blocks, not native streaming/job ownership.
 * Every worker gets exclusive scratch state; contention retains native miniz.
 * Contexts live until process exit, so suspend cannot invalidate an active job. */
#include "utils/asset_decompress.h"
#include "utils/logger.h"
#include "utils/perf_trace.h"
#include "libdeflate.h"
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

#define DECODER_COUNT 4
static struct {
    struct libdeflate_decompressor *decoder;
    atomic_uint busy;
} slots[DECODER_COUNT];
static unsigned (*native_decode)(void *,unsigned,const void *,unsigned,int);
static atomic_uint installed;
#ifdef DEBUG_SOLOADER
static atomic_uint decoded, fallback, rejected, contention;
#define DECODE_STAT(counter) do { if(diagnostic)atomic_fetch_add_explicit(&(counter),1,memory_order_relaxed); } while(0)
#else
#define DECODE_STAT(counter) ((void)0)
#endif
_Static_assert(ATOMIC_INT_LOCK_FREE == 2, "decoder claims must not block");

static int decompress_block(void *out,unsigned *expected,const void *in,unsigned size) {
    if(!expected || (!out && *expected) || (!in && size))return 0;
    const unsigned capacity=*expected; /* Native does not modify this value. */
#ifdef DEBUG_SOLOADER
    const int diagnostic=mcsm_logging_enabled();
#endif
    uint64_t started=mcsm_perf_begin(PERF_DECOMPRESS);
    /* Use subtraction to avoid range-end overflow. Keep unusual/overlapping
     * calls on the original implementation, including its exact error result. */
    uintptr_t a=(uintptr_t)out,b=(uintptr_t)in;
    int separate=a>b ? a-b>=size : b-a>=capacity;
    int attempted=0,ok=0;
    if(out && in && capacity && size && separate) {
        for(unsigned i=0;i<DECODER_COUNT;i++) {
            if(!slots[i].decoder)continue;
            unsigned idle=0;
            if(!atomic_compare_exchange_strong_explicit(&slots[i].busy,&idle,1,
                    memory_order_acquire,memory_order_relaxed))continue;
            attempted=1;
            /* NULL actual_out enforces an EXACT decoded length. Never silently
             * accept a short block which would leave stale bytes in the asset. */
            ok=libdeflate_deflate_decompress(slots[i].decoder,in,size,out,capacity,NULL)
                ==LIBDEFLATE_SUCCESS;
            atomic_store_explicit(&slots[i].busy,0,memory_order_release);
            if(ok) { DECODE_STAT(decoded); } else { DECODE_STAT(rejected); }
            break;
        }
        if(!attempted) { DECODE_STAT(contention); }
    }
    if(!ok) {
        /* A failed fast decode may have touched output. Native raw DEFLATE
         * rewrites its output from byte zero and uses no external dictionary. */
        ok=native_decode(out,capacity,in,size,4)==capacity;
        DECODE_STAT(fallback);
    }
    mcsm_perf_end(PERF_DECOMPRESS,started,ok?capacity:0);
    return ok;
}

void mcsm_asset_decompress_snapshot(unsigned values[5]) {
    values[0]=atomic_load_explicit(&installed,memory_order_relaxed);
#ifdef DEBUG_SOLOADER
    values[1]=atomic_load_explicit(&decoded,memory_order_relaxed);
    values[2]=atomic_load_explicit(&fallback,memory_order_relaxed);
    values[3]=atomic_load_explicit(&rejected,memory_order_relaxed);
    values[4]=atomic_load_explicit(&contention,memory_order_relaxed);
#else
    values[1]=values[2]=values[3]=values[4]=0;
#endif
}

void mcsm_asset_decompress_patch(so_module *engine) {
    if(!engine || atomic_load_explicit(&installed,memory_order_relaxed))return;
    const char *entry="_ZN11Compression14ZlibDecompressEPvPjPKvj";
    const char *original="_Z27tinfl_decompress_mem_to_memPvjPKvji";
    uintptr_t address=so_symbol(engine,entry),decode=so_symbol(engine,original);
    static const uint32_t entry_code[]={
        0xe92d4010,0xe24dd008,0xe1a04001,0xe3a0c004,0xe5911000,0xe58dc000,
        0xebffff4b,0xe5943000,0xe0630000,0xe16f0f10,0xe1a002a0,0xe28dd008,0xe8bd8010
    };
    static const uint32_t decode_code[]={
        0xe92d4010,0xe24ddc2b,0xe24dd008,0xe28dcc2b,0xe28d4c0b,0xe28cc010,
        0xe58d1014,0xe58d3010,0xe1a01002,0xe59cc000,0xe1a03000,0xe58d0000,
        0xe28d2010,0xe3ccc006,0xe28d0018,0xe38cc004,0xe58dc008,0xe28dc014,
        0xe58dc004,0xe3a0c000,0xe58dc018,0xebfff815,0xe2844008,0xe3500000,
        0x05140af4,0x13e00000,0xe28ddc2b,0xe28dd008,0xe8bd8010
    };
    if(!address || !decode || address-engine->text_base!=0xcf0becu ||
       decode-engine->text_base!=0xcf0938u ||
       !so_text_range_valid(engine,address,sizeof(entry_code)) ||
       !so_text_range_valid(engine,decode,sizeof(decode_code)) ||
       so_symbol_size(engine,entry)!=sizeof(entry_code) ||
       so_symbol_size(engine,original)!=sizeof(decode_code) ||
       memcmp((void *)address,entry_code,sizeof(entry_code)) ||
       memcmp((void *)decode,decode_code,sizeof(decode_code))) {
        _log_print(LT_WARN,"DECOMPRESS: native ABI differs; original decoder retained");
        return;
    }
    unsigned count=0;
    for(unsigned i=0;i<DECODER_COUNT;i++) {
        slots[i].decoder=libdeflate_alloc_decompressor();
        if(slots[i].decoder)count++;
    }
    if(!count) {
        _log_print(LT_WARN,"DECOMPRESS: no scratch memory; original decoder retained");
        return;
    }
    native_decode=(void *)decode;
    (void)hook_addr(address,(uintptr_t)decompress_block);
    atomic_store_explicit(&installed,1,memory_order_relaxed);
    _log_print(LT_INFO,"DECOMPRESS: libdeflate 1.26, %u independent contexts; native fallback",count);
}
