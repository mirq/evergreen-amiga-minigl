#include "minigl_r200_internal.h"
#include "debug_output.h"

struct SubmitSlot *BuildSubmitSlot(
    struct MiniGLR200Context *context)
{
    return &context->submitSlots[context->buildSlot];
}

/* Persistent, fixed-size event records survive a hard reboot and avoid the
 * formatting/runtime dependencies that caused trouble in this freestanding
 * library. This is intentionally low-volume: segment lifecycle and failures
 * only, never the normal per-draw path. */
void StreamDiagEvent(struct MiniGLR200Context *context, ULONG event,
                     ULONG argument0, ULONG argument1)
{
#if R200_STREAM_DIAG
    extern struct DosLibrary *DOSBase;
    static ULONG sequence;
    BPTR file;
    ULONG record[12];

    if (!DOSBase)
        return;
    file = Open((STRPTR)"Work:r200_streamdiag.bin", MODE_OLDFILE);
    if (file)
        (void)Seek(file, 0, OFFSET_END);
    else
        file = Open((STRPTR)"Work:r200_streamdiag.bin", MODE_NEWFILE);
    if (!file)
        return;
    record[0] = 0x52325344UL; /* 'R2SD' */
    record[1] = ++sequence;
    record[2] = event;
    record[3] = context ? context->buildSlot : 0xffffffffUL;
    record[4] = context ? context->submitSlots[0].segmentCursor : 0;
    record[5] = context ? context->submitSlots[1].segmentCursor : 0;
    record[6] = context && context->segment.valid
                    ? context->segment.info.Id : 0xffffffffUL;
    record[7] = context && context->segment.valid
                    ? context->segment.info.Bytes : 0;
    record[8] = context && context->segment.valid
                    ? (ULONG)context->segment.info.GpuAddress : 0;
    record[9] = argument0;
    record[10] = argument1;
    record[11] = context ? context->deviceEpoch : 0;
    (void)Write(file, record, sizeof(record));
    Close(file);
#else
    (void)context;
    (void)event;
    (void)argument0;
    (void)argument1;
#endif
}

#if !R200_PPC_FRONTEND
/*
 * CP-emit submission for the native 68k library. Radeon9200.chip 0.41
 * removed Radeon3DExecute/CommitBatch/CommitStateBatch; the same semantic
 * records now go through the shared emitter (radeon3d_emit.c, wrapped by
 * MGLPPCEmitBatch in r200_cp_emit.c) and run as an indirect buffer.
 */
#include <libraries/minigl_ppc_cp_emit.h>

#define R200_CP_SEGMENT_BYTES \
    (SUBMIT_SLOT_COUNT * R200_CP_SLOT_DWORDS * sizeof(ULONG))
#define R200_CP_SURFACE_TILED 0x80000000UL

ULONG MGLPPCClearBlend;
/* CP-path profile (perf counters on): printed when the context closes. */
ULONG EgT[24], EgN[24];
ULONG CpEmitTicks, CpCopyTicks, CpDispatchTicks, CpCopyDwords, CpBatches;
ULONG R68KFrontTicks;
/* CP dword count last dispatched from each slot's region (stall dumps). */
ULONG CpSlotDwords[SUBMIT_SLOT_COUNT];

/* A fence that never retires: write the stalled slot's records and the CP
 * stream it produced (host order) to T:cphang<n>.bin for offline decoding. */
void CpDumpStalledSlot(struct MiniGLR200Context *context, ULONG slotIndex)
{
    extern struct DosLibrary *DOSBase;
    static ULONG dumps;
    struct SubmitSlot *slot = &context->submitSlots[slotIndex];
    char path[] = "PI0:mgldiag/cphang0.bin";
    ULONG header[4], index, count = CpSlotDwords[slotIndex];
    const volatile ULONG *cp;
    BPTR file;

    if (!DOSBase || dumps >= 3UL || !context->cpSegment.CpuAddress)
        return;
    path[18] = (char)('0' + dumps++);
    file = Open((STRPTR)path, MODE_NEWFILE);
    if (!file)
        return;
    header[0] = 0x43504847UL; /* 'CPHG' */
    header[1] = slot->recordCount;
    header[2] = count;
    header[3] = slotIndex;
    Write(file, header, sizeof(header));
    Write(file, slot->records, slot->recordCount * sizeof(ULONG));
    cp = (const volatile ULONG *)((UBYTE *)context->cpSegment.CpuAddress +
                                  slotIndex * R200_CP_SLOT_DWORDS * sizeof(ULONG));
    for (index = 0; index < count; ++index) {
        ULONG v = cp[index];
        v = (v >> 24) | ((v >> 8) & 0xff00UL) | ((v << 8) & 0xff0000UL) | (v << 24);
        Write(file, &v, sizeof(v));
    }
#if MGL_EVERGREEN
    {
        /* the slot's array ring part: GPU base, bytes, then the bytes */
        ULONG ring[2], i;
        ring[0] = context->egRing.GpuAddress + slotIndex * 0x80000UL;
        ring[1] = context->egRingCursor[slotIndex];
        Write(file, ring, sizeof(ring));
        if (context->egRing.CpuAddress)
            for (i = 0; i < ring[1] / 4UL; ++i) {
                ULONG v = ((volatile ULONG *)((UBYTE *)context->egRing.CpuAddress +
                                              slotIndex * 0x80000UL))[i];
                Write(file, &v, sizeof(v));
            }
    }
#endif
    Close(file);
}
/* Emitter switches the PPC frontend reads from ENV: (defaults). */
ULONG MGLPPCStateMemo = 1;
ULONG MGLPPCPalVar;
/* 68k build switches (Makefile_dispatch_r68k.gcc): the PPC frontend's
 * bus-saving vertex paths. Indexed draws and TCL6 need segment streaming. */
#ifndef R68K_INDEXED
#define R68K_INDEXED 0
#endif
#ifndef R68K_TCL6
#define R68K_TCL6 0
#endif
#ifndef R68K_TCL5
#define R68K_TCL5 0
#endif
ULONG MGLPPCTcl6 = R68K_TCL6;
ULONG MGLPPCTcl5 = R68K_TCL5;
ULONG MGLPPCNoTcl7;
BOOL MGLPPCIndexedDraws = R68K_INDEXED;
void R200PPCTraceStr(const char *s) { (void)s; }

static void CpResolveFill(struct MGLPPCEmitSurface *out,
                          const struct Radeon3DSurface *surface, BOOL tiled)
{
    out->cpuAddress = (ULONG)surface->CpuAddress;
    out->gpuAddress = surface->GpuAddress;
    out->pitch = surface->Pitch;
    out->width = surface->Width;
    out->height = surface->Height;
    out->format = surface->Format | (tiled ? R200_CP_SURFACE_TILED : 0UL);
}

/* Enters a texture surface into the resolve cache (a new import or a
 * swapped-in spare would otherwise cost a scan of every texture). */
/* Handles are bitmap and surface pointers: aligned, so the low bits say
 * little. Multiplicative hash, a few slots probed. */
#define CP_RESOLVE_PROBE 8UL
static ULONG CpResolveSlot(ULONG handle)
{
    return ((handle * 2654435761UL) >> 24) & (R200_CP_RESOLVE_CACHE - 1UL);
}

void CpResolveRemember(struct MiniGLR200Context *context,
                       struct Radeon3DSurface *surface)
{
    ULONG handle = (ULONG)surface->Handle, slot, k, use;
    if (!handle)
        return;
    slot = CpResolveSlot(handle);
    use = slot;
    for (k = 0; k < CP_RESOLVE_PROBE; ++k) {
        ULONG s = (slot + k) & (R200_CP_RESOLVE_CACHE - 1UL);
        struct Radeon3DSurface *old = context->cpResolveSurface[s];
        if (context->cpResolveHandle[s] == handle || !old ||
            (ULONG)old->Handle != context->cpResolveHandle[s]) {
            use = s;        /* the same handle, a free or a stale slot */
            break;
        }
    }
    context->cpResolveHandle[use] = handle;
    context->cpResolveSurface[use] = surface;
}

static BOOL CpResolveSurface(void *user, ULONG handle,
                             struct MGLPPCEmitSurface *out)
{
    struct MiniGLR200Context *context = user;
    struct Radeon3DSurface *surface;
    ULONG index, slot;

    if (!handle)
        return FALSE;
    surface = TargetSurface(context);
    if ((ULONG)surface->Handle == handle) {
        CpResolveFill(out, surface, FALSE);
        return TRUE;
    }
    if ((ULONG)context->depthSurface.Handle == handle) {
        CpResolveFill(out, &context->depthSurface, FALSE);
        return TRUE;
    }
    for (index = 0; index < R200_SCREEN_BUFFERS; ++index)
        if ((ULONG)context->surfaces[index].Handle == handle) {
            CpResolveFill(out, &context->surfaces[index], FALSE);
            return TRUE;
        }
    slot = CpResolveSlot(handle);
    for (index = 0; index < CP_RESOLVE_PROBE; ++index) {
        ULONG s = (slot + index) & (R200_CP_RESOLVE_CACHE - 1UL);
        surface = context->cpResolveSurface[s];
        if (context->cpResolveHandle[s] == handle && surface &&
            (ULONG)surface->Handle == handle) {
            CpResolveFill(out, surface, FALSE);
            return TRUE;
        }
    }
    for (index = 0; index < MAX_TEXTURES; ++index) {
        surface = &context->textures[index].surface;
        if ((ULONG)surface->Handle == handle) {
            CpResolveRemember(context, surface);
            CpResolveFill(out, surface, FALSE);
            return TRUE;
        }
    }
    return FALSE;
}

static BOOL EnsureCpSegment(struct MiniGLR200Context *context)
{
    ULONG index;

    if (context->cpSegmentEpoch == context->deviceEpoch &&
        context->cpSegment.CpuAddress)
        return TRUE;
    if (!context->cpStaging) {
        context->cpStaging = AllocMem(R200_CP_SLOT_DWORDS * sizeof(ULONG),
                                      MEMF_PUBLIC);
        if (!context->cpStaging)
            return FALSE;
    }
    for (index = 0; index < R200_CP_RESOLVE_CACHE; ++index) {
        context->cpResolveHandle[index] = 0;
        context->cpResolveSurface[index] = NULL;
    }
    ZeroMemory(&context->cpSegment, sizeof(context->cpSegment));
    context->cpSegment.Size = sizeof(context->cpSegment);
    if (!Radeon3DAllocSegment(context->device, R200_CP_SEGMENT_BYTES,
                              &context->cpSegment) ||
        context->cpSegment.Version != RADEON3D_SEGMENT_VERSION ||
        !context->cpSegment.CpuAddress ||
        context->cpSegment.Bytes < R200_CP_SEGMENT_BYTES) {
        dbg_puts("[minigl] cp segment alloc failed\n");
        ZeroMemory(&context->cpSegment, sizeof(context->cpSegment));
        return FALSE;
    }
    context->cpSegmentEpoch = context->deviceEpoch;
    dbg_puts("[minigl] cp segment cpu=");
    dbg_hex32((ULONG)context->cpSegment.CpuAddress);
    dbg_puts(" gpu=");
    dbg_hex32(context->cpSegment.GpuAddress);
    dbg_puts(" target cpu=");
    dbg_hex32((ULONG)TargetSurface(context)->CpuAddress);
    dbg_newline();
    return TRUE;
}

void ReleaseCpSegment(struct MiniGLR200Context *context)
{
    {
        dbg_puts("[minigl] cp batches=");
        dbg_u32(CpBatches);
        dbg_puts(" dwords=");
        dbg_u32(CpCopyDwords);
        dbg_puts(" emit_ticks=");
        dbg_u32(CpEmitTicks);
        dbg_puts(" copy_ticks=");
        dbg_u32(CpCopyTicks);
        dbg_puts(" dispatch_ticks=");
        dbg_u32(CpDispatchTicks);
        dbg_newline();
    }
#if MGL_EVERGREEN && R200_PERF_TIMING
    {
        extern ULONG EgStatDraws, EgStatVtxDwords, EgStatConstUploads, EgStatStride[17],
                     EgStatTcl, EgStatClears, EgStatTexBinds, EgStatShaderBinds,
                     EgStatPresentFenceTicks, EgStatVblankTicks, EgStatPresents;
        struct PerfMetrics *p = &context->perf;
        ULONG k;
        dbg_puts("[egperf] rate="); dbg_u32(PerfClockRate());
        dbg_puts(" frames="); dbg_u32(p->frames);
        dbg_puts(" presents="); dbg_u32(EgStatPresents);
        dbg_puts(" draws="); dbg_u32(EgStatDraws);
        dbg_puts(" tcl="); dbg_u32(EgStatTcl);
        dbg_puts(" clears="); dbg_u32(EgStatClears);
        dbg_puts(" vtxdw="); dbg_u32(EgStatVtxDwords);
        dbg_puts(" consts="); dbg_u32(EgStatConstUploads);
        dbg_puts(" texbinds="); dbg_u32(EgStatTexBinds);
        dbg_puts(" shbinds="); dbg_u32(EgStatShaderBinds);
        dbg_newline();
        dbg_puts("[egperf] strides:");
        for (k = 0; k < 17; ++k)
            if (EgStatStride[k]) { dbg_puts(" "); dbg_u32(k); dbg_puts("="); dbg_u32(EgStatStride[k]); }
        dbg_newline();
        dbg_puts("[egperf] ticks present_fence="); dbg_u32(EgStatPresentFenceTicks);
        dbg_puts(" vblank="); dbg_u32(EgStatVblankTicks);
        dbg_puts(" wait="); dbg_u32(p->waitTicks);
        dbg_puts(" front="); dbg_u32(R68KFrontTicks);
        dbg_puts(" frontend="); dbg_u32(p->frontendTicks);
        dbg_puts(" execute="); dbg_u32(p->executeTicks);
        dbg_puts(" present="); dbg_u32(p->presentTicks);
        dbg_puts(" texup="); dbg_u32(p->textureUploadTicks);
        dbg_puts(" texbytes="); dbg_u32(p->textureUploadBytes);
        dbg_newline();
        dbg_puts("[egperf] prims="); dbg_u32(p->primitives);
        dbg_puts(" invtx="); dbg_u32(p->inputVertices);
        dbg_puts(" subvtx="); dbg_u32(p->submittedVertices);
        dbg_puts(" drawrec="); dbg_u32(p->drawRecords);
        dbg_puts(" merges="); dbg_u32(p->drawMerges);
        dbg_puts(" submits="); dbg_u32(p->submits);
        dbg_puts(" fencewaits="); dbg_u32(p->fenceWaits);
        dbg_puts(" bufw="); dbg_u32(p->bufferWaits);
        dbg_puts(" texw="); dbg_u32(p->textureWaits);
        dbg_puts(" drainw="); dbg_u32(p->drainWaits);
        dbg_puts(" statecalls="); dbg_u32(p->stateCalls);
        dbg_puts(" noops="); dbg_u32(p->stateNoops);
        dbg_newline();
    }
#endif
    if (context->device && context->cpSegment.CpuAddress &&
        context->cpSegmentEpoch == context->deviceEpoch)
        (void)Radeon3DFreeSegment(context->device, context->cpSegment.Id);
    ZeroMemory(&context->cpSegment, sizeof(context->cpSegment));
    context->cpSegmentEpoch = 0;
    if (context->cpStaging)
        FreeMem(context->cpStaging, R200_CP_SLOT_DWORDS * sizeof(ULONG));
    context->cpStaging = NULL;
}

/* Time the CPU spends waiting on GPU fences (all builds; the clock is read only when a wait happens):
 * glGetIntegerv(0x52474c08) answers the milliseconds since the last query, 0x52474c09 the waits. */
ULONG EgWaitTicks, EgWaitCount;
static BOOL EgTimedWaitFence(struct Radeon3DDevice *device, ULONG fence, ULONG timeout)
{
    ULONG t0 = PerfClock();
    BOOL ok = Radeon3DWaitFence(device, fence, timeout);
    EgWaitTicks += PerfClock() - t0;
    EgWaitCount++;
    return ok;
}

/* Emit one submit slot and dispatch it. The slot's CP region is free: the
 * caller retired this slot's previous fence (WaitSubmitSlot) before
 * building into it. */
static BOOL CpSubmitSlot(struct MiniGLR200Context *context,
                         struct SubmitSlot *slot, ULONG *fenceOut)
{
    struct MGLPPCEmitVertices vertices, *vertexDesc = NULL;
    struct Radeon3DIndirect indirect;
    ULONG *staging, count, index, byteOffset, t0, t1;
    volatile ULONG *destination;
    static ULONG failReports;

    *fenceOut = 0;
    if (!(context->radeonCaps & RADEON3D_CAP_INDIRECT_DISPATCH) ||
        !EnsureCpSegment(context))
        return FALSE;
    staging = context->cpStaging;
    if (slot->commitMode && slot->drawCount && slot->residentDraws) {
        /* Resident draws: one base for every Radeon3D segment, so draws
         * from several resident buffers share one batch. */
        ZeroMemory(&vertices, sizeof(vertices));
        vertices.gpuAddress = context->cpSegment.GpuAddress -
                              context->cpSegment.Id * RADEON3D_MAX_SEGMENT_BYTES;
        vertices.bytes = RADEON3D_MAX_SEGMENTS * RADEON3D_MAX_SEGMENT_BYTES;
        vertices.drawCount = slot->drawCount;
        vertices.stateBatch = FALSE;
        vertices.offsets = slot->vertexOffsets;
        vertices.indexOffsets = slot->indexOffsets;
#if R200_CPEMIT_68K
        vertices.streams = slot->hasStreams ? slot->streams : NULL;
        vertices.resident = 1;
#endif
        vertexDesc = &vertices;
    } else if (slot->commitMode && slot->drawCount && context->segment.valid) {
        ZeroMemory(&vertices, sizeof(vertices));
        vertices.gpuAddress = context->segment.info.GpuAddress;
        vertices.bytes = context->segment.info.Bytes;
        vertices.drawCount = slot->drawCount;
        vertices.stateBatch = slot->stateBatch;
        vertices.offsets = slot->stateBatch
                               ? (const ULONG *)slot->stateBatchDraws
                               : slot->vertexOffsets;
        vertices.indexOffsets = MGLPPCIndexedDraws ? slot->indexOffsets : NULL;
        vertexDesc = &vertices;
    }
    t0 = context->perfEnabled ? PerfClock() : 0;
#if MGL_EVERGREEN
    /* native Evergreen commands; commit-mode batches (resident draws) are
     * not served yet */
    (void)vertexDesc;
    if (slot->commitMode && slot->drawCount) {
        count = 0;
        MGLPPCEmitFailStage = 0x3001UL;
    } else {
        extern volatile ULONG *EgCpMirror;
        EGT_BEGIN();
        /* written through to the slot as it is built: the bus writes
         * overlap the emitter's work (eg_cp.h EG_CP_MIRROR) */
        EgCpMirror = (volatile ULONG *)((UBYTE *)context->cpSegment.CpuAddress +
                                        context->buildSlot * R200_CP_SLOT_DWORDS *
                                        sizeof(ULONG));
        count = EgEmitBatch(staging, R200_CP_SLOT_DWORDS, context->buildSlot,
                            slot->records, slot->recordCount,
                            CpResolveSurface, context);
        EgCpMirror = NULL;
        EGT_END(3);
        MGLPPCEmitFailStage = count ? 0 : (EgEmitFailStage ? EgEmitFailStage : 0x3002UL);
    }
#else
    count = MGLPPCEmitBatch(staging, slot->records, slot->recordCount,
                            vertexDesc, CpResolveSurface, context);
#endif
    if (t0) {
        t1 = PerfClock();
        CpEmitTicks += t1 - t0;
        t0 = t1;
    }
    if (!count && !MGLPPCEmitFailStage) {
        /* Built fine but produced nothing (an empty or fully culled
         * batch): nothing to run; the caller drops the slot (fence 0). */
        return TRUE;
    }
    if (!count || count > R200_CP_SLOT_DWORDS - 1UL) {
        if (failReports < 16UL) {
            ++failReports;
            dbg_puts("[minigl] cp emit fail stage=");
            dbg_hex32(MGLPPCEmitFailStage);
            dbg_puts(" rec=");
            dbg_u32(slot->recordCount);
            dbg_puts(" op=");
            dbg_u32(slot->records[0]);
            dbg_puts(" draws=");
            dbg_u32(slot->drawCount);
            dbg_puts(" resident=");
            dbg_u32(slot->residentDraws);
            {
                ULONG w = 0;
                dbg_puts(" ops:");
                while (w + 1UL < slot->recordCount && slot->records[w + 1UL] >= 2UL) {
                    dbg_puts(" ");
                    dbg_u32(slot->records[w]);
                    dbg_puts("/");
                    dbg_u32(slot->records[w + 1UL]);
                    w += slot->records[w + 1UL];
                }
            }
            dbg_newline();
        }
        return FALSE;
    }
    /* Classic CP indirect dispatch needs an even dword count. */
    if (count & 1UL)
        staging[count++] = 0x80000000UL;    /* EndBuffer pads already */
#if MGL_EVERGREEN
    {
        /* MGLEgDump=n: the n-th command buffer to PI0:mgldiag/ib.bin */
        static LONG dumpAt = -1;
        static ULONG seen;
        if (dumpAt < 0) {
            char v[12];
            LONG k = 0;
            dumpAt = 0;
            if (GetVar("MGLEgDump", v, sizeof(v), 0) > 0)
                while (v[k] >= '0' && v[k] <= '9')
                    dumpAt = dumpAt * 10 + (v[k++] - '0');
        }
        if (dumpAt > 0 && ++seen == (ULONG)dumpAt) {
            BPTR f = Open("PI0:mgldiag/ib.bin", MODE_NEWFILE);
            if (f) {
                Write(f, staging, count * 4);
                Close(f);
            }
        }
    }
#endif
    byteOffset = context->buildSlot * R200_CP_SLOT_DWORDS * sizeof(ULONG);
    destination = (volatile ULONG *)((UBYTE *)context->cpSegment.CpuAddress +
                                     byteOffset);
#if MGL_EVERGREEN
    /* Evergreen.chip runs indirect buffers with the CP's 32-bit swap: the
     * 68k's own longs */
    {
    EGT_BEGIN();
    /* the emitter wrote the slot through already; only an odd count's
     * padding above is new */
    if (count >= 1UL)
        destination[count - 1UL] = staging[count - 1UL];
    EGT_END(4);
    }
#else
    /* The CP reads little-endian dwords. */
    for (index = 0; index < count; ++index) {
        ULONG value = staging[index];
        destination[index] = (value >> 24) | ((value >> 8) & 0xff00UL) |
                             ((value << 8) & 0xff0000UL) | (value << 24);
    }
#endif
    (void)destination[count - 1UL];
    CpSlotDwords[context->buildSlot] = count;
    {
        static ULONG batches, dwords, records, inlineSlots;
        ++batches;
        dwords += count;
        records += slot->recordCount;
        if (!(slot->commitMode && slot->residentDraws))
            ++inlineSlots;
        if (!(batches & 511UL)) {
            dbg_puts("[minigl68k] 512 batches: cp dwords=");
            dbg_u32(dwords);
            dbg_puts(" record dwords=");
            dbg_u32(records);
            dbg_puts(" inline batches=");
            dbg_u32(inlineSlots);
            dbg_newline();
            dwords = records = inlineSlots = 0;
        }
    }
    /* The next build slot was retired by the caller (WaitSubmitSlot):
     * its half of the index ring is free again. */
    context->indexCursor[(context->buildSlot + 1UL) % SUBMIT_SLOT_COUNT] = 0;
    CpCopyDwords += count;
    CpBatches++;
    if (t0) {
        t1 = PerfClock();
        CpCopyTicks += t1 - t0;
        t0 = t1;
    }
    ZeroMemory(&indirect, sizeof(indirect));
    indirect.Size = sizeof(indirect);
    indirect.Version = RADEON3D_INDIRECT_VERSION;
    indirect.SegmentId = context->cpSegment.Id;
    indirect.ByteOffset = byteOffset;
    indirect.DwordCount = count;
#if MGL_EVERGREEN
    if (!Radeon3DDispatchIndirect(context->device, &indirect, fenceOut)) {
        /* built on the engine state of our last buffer, but something else
         * ran meanwhile: once more with the full state */
        extern BOOL EgDispatchStale, EgEmitForceFull;
        if (EgDispatchStale) {
            EgEmitForceFull = TRUE;
            count = EgEmitBatch(staging, R200_CP_SLOT_DWORDS, context->buildSlot,
                                slot->records, slot->recordCount,
                                CpResolveSurface, context);
            if (count && count <= R200_CP_SLOT_DWORDS - 1UL) {
                if (count & 1UL)
                    staging[count++] = 0x80000000UL;
                for (index = 0; index < count; ++index)
                    destination[index] = staging[index];
                (void)destination[count - 1UL];
                indirect.DwordCount = count;
                CpSlotDwords[context->buildSlot] = count;
                (void)Radeon3DDispatchIndirect(context->device, &indirect, fenceOut);
            }
        }
    }
    if (!*fenceOut) {
#else
    if (!Radeon3DDispatchIndirect(context->device, &indirect, fenceOut) ||
        !*fenceOut) {
#endif
        if (failReports < 16UL) {
            ++failReports;
            dbg_puts("[minigl] cp dispatch fail fence=");
            dbg_hex32(*fenceOut);
            dbg_puts(" count=");
            dbg_u32(count);
            dbg_newline();
        }
#if MGL_EVERGREEN
        {
            static BOOL dumped;
            if (!dumped) {
                ULONG k;
                dumped = TRUE;
                CpSlotDwords[context->buildSlot] = count;
                dbg_puts("[minigl] dispatch failed in slot ");
                dbg_u32(context->buildSlot);
                for (k = 0; k < SUBMIT_SLOT_COUNT; ++k) {
                    dbg_puts(" s");
                    dbg_u32(k);
                    dbg_puts(":inflight=");
                    dbg_u32(context->submitSlots[k].inFlight);
                    dbg_puts(",fence=");
                    dbg_hex32(context->submitSlots[k].fence);
                }
                dbg_newline();
                for (k = 0; k < SUBMIT_SLOT_COUNT; ++k)
                    CpDumpStalledSlot(context, k);
            }
        }
#endif
        *fenceOut = 0;
        return FALSE;
    }
    if (t0)
        CpDispatchTicks += PerfClock() - t0;
#if MGL_EVERGREEN
    {
        /* MGLEgSync=1: each batch waited for at once; the first one that
         * does not finish is written to PI0:mgldiag/hang.bin (records, the
         * command buffer, the slot's array ring part) */
        static LONG sync = -1;
        if (sync < 0) {
            char v[4];
            sync = GetVar("MGLEgSync", v, sizeof(v), 0) > 0 && v[0] == '1';
        }
        if (sync > 0 && !EgTimedWaitFence(context->device, *fenceOut, 2000)) {
            BPTR f = Open("PI0:mgldiag/hang.bin", MODE_NEWFILE);
            dbg_puts("[minigl] sync: batch hung, dumped\n");
            if (f) {
                ULONG hdr[6];
                ULONG ringBytes = context->egRingCursor[context->buildSlot];
                hdr[0] = 0x48414e47UL;
                hdr[1] = slot->recordCount;
                hdr[2] = count;
                hdr[3] = ringBytes;
                hdr[4] = context->egRing.GpuAddress + context->buildSlot * 0x80000UL;
                hdr[5] = context->buildSlot;
                Write(f, hdr, sizeof(hdr));
                Write(f, slot->records, slot->recordCount * 4);
                Write(f, staging, count * 4);
                if (context->egRing.CpuAddress && ringBytes) {
                    ULONG i, buf[256];
                    volatile ULONG *src = (volatile ULONG *)((UBYTE *)context->egRing.CpuAddress +
                                                             context->buildSlot * 0x80000UL);
                    for (i = 0; i < ringBytes / 4; i += 256) {
                        ULONG k, n = ringBytes / 4 - i > 256 ? 256 : ringBytes / 4 - i;
                        for (k = 0; k < n; ++k) buf[k] = src[i + k];
                        Write(f, buf, n * 4);
                    }
                }
                Close(f);
            }
            sync = 0;
        }
    }
#endif
    return TRUE;
}
#endif

void ResetSubmitSlot(struct SubmitSlot *slot)
{
#if R200_CPEMIT_68K
    slot->hasStreams = FALSE;
#endif
    slot->residentDraws = 0;
    slot->recordCount = 0;
    slot->generatedDwordCount = 0;
    slot->queuedTextureCount = 0;
    slot->lastDrawOffset = 0;
    slot->lastDrawHeaderDwords = 0;
    slot->fence = 0;
    slot->deviceEpoch = 0;
    slot->lastDrawValid = FALSE;
    slot->inFlight = FALSE;
    slot->commitMode = FALSE;
    slot->modeDecided = FALSE;
    slot->stateBatch = FALSE;
    slot->expanded = FALSE;
    slot->drawCount = 0;
    /* segmentCursor deliberately survives the reset: the RV280 fetch
     * caches never re-read rewritten lines at the same address, so vertex
     * data must only ever be written at fresh segment offsets. */
}

BOOL EnsureStreamSegment(struct MiniGLR200Context *context)
{
    if (context->segment.valid)
        return TRUE;
    context->segment.info.Size = sizeof(context->segment.info);
    if (!Radeon3DAllocSegment(context->device, SEGMENT_BYTES,
                              &context->segment.info) ||
        context->segment.info.Version != RADEON3D_SEGMENT_VERSION) {
        StreamDiagEvent(context, 2UL, context->segment.info.Version, 0);
        return FALSE;
    }
    context->segment.valid = TRUE;
    StreamDiagEvent(context, 1UL, context->segment.info.Id,
                    (ULONG)context->segment.info.GpuAddress);
    return TRUE;
}

void ReleaseStreamSegment(struct MiniGLR200Context *context)
{
    ULONG index;
    if (context->segment.valid) {
        (void)Radeon3DFreeSegment(context->device,
                                  context->segment.info.Id);
        context->segment.valid = FALSE;
    }
    /* Teardown: retire parked segments. Each carries the fence of its last
     * commit; wait briefly for stragglers so the service never validates a
     * CommitBatch against an id that is already back in its pool. */
    for (index = 0; index < context->deferredSegmentCount; ++index) {
        struct DeferredSegment *entry = &context->deferredSegments[index];
        if (entry->deviceEpoch == context->deviceEpoch &&
            !Radeon3DTestFence(context->device, entry->fence))
            (void)EgTimedWaitFence(context->device, entry->fence, 1000UL);
        (void)Radeon3DFreeSegment(context->device, entry->segmentId);
    }
    context->deferredSegmentCount = 0;
}

/* Return every parked segment whose fence has retired (or whose epoch died
 * with a recovered device). Cheap enough to call from present and from the
 * rotation path itself. */
void ReapDeferredSegments(struct MiniGLR200Context *context)
{
#if R200_ASYNC_ROTATION
    ULONG index, kept, slotIndex;
    if (!context->deferredSegmentCount)
        return;
    for (index = 0, kept = 0; index < context->deferredSegmentCount;
         ++index) {
        struct DeferredSegment *entry = &context->deferredSegments[index];
        BOOL pending = FALSE;
        if (!context->device || entry->deviceEpoch != context->deviceEpoch)
            continue; /* The closed device already released this lease. */
        /* A slot is reset only after retirement (or device invalidation).
         * Historical public fence tokens cannot be polled after a new submit. */
        for (slotIndex = 0; slotIndex < SUBMIT_SLOT_COUNT; ++slotIndex) {
            struct SubmitSlot *slot = &context->submitSlots[slotIndex];
            if (slot->inFlight && slot->deviceEpoch == entry->deviceEpoch &&
                slot->fence == entry->fence)
                pending = TRUE;
        }
        if (pending) {
            context->deferredSegments[kept++] = *entry;
        } else {
            (void)Radeon3DFreeSegment(context->device, entry->segmentId);
        }
    }
    context->deferredSegmentCount = kept;
#else
    (void)context;
#endif
}

BOOL SegmentHalfFits(struct MiniGLR200Context *context,
                     const struct SubmitSlot *slot, ULONG vertexBytes)
{
    (void)context;
    return slot->segmentCursor + vertexBytes <= SEGMENT_HALF_BYTES;
}

/*
 * Move to a freshly allocated segment once the build half cannot hold the
 * next draw.
 *
 * Streaming commits place vertices in the build slot's segment half, and
 * the RV280 fetch caches make rewriting recently fetched lines unsafe, so
 * each half fills monotonically. The pending commit-mode records still name
 * offsets inside the current segment and a CommitBatch carries exactly one
 * SegmentId, so they are submitted BEFORE the switch; after Submit at most
 * one slot is in flight (it drains its sibling before flipping) and that
 * slot's fence is the only reader guard the old segment needs.
 *
 * The new segment is allocated BEFORE the old one is released. The service
 * hands out the lowest free slot index, so holding the old allocation
 * forces the replacement onto a different pool slot - a different VRAM
 * region - instead of silently recycling the same addresses. With async
 * rotation (R200_ASYNC_ROTATION) the old segment is then parked with its
 * fence until ReapDeferredSegments returns it to the pool, so no mid-frame
 * WaitAllSubmissions stall occurs; when the park ring is full the rotation
 * falls back to retiring that single fence inline. Nothing else references
 * the old segment after the switch: record chains are empty, cursors reset,
 * and parked entries keep their own id/fence pairs.
 */
BOOL RotateStreamSegment(struct MiniGLR200Context *context,
                         ULONG vertexBytes)
{
#if R200_PPC_FRONTEND
    /* Pool rotation across the CPU boundary: land the records that
     * reference the current segment, then switch to the next host-leased
     * segment whose GPU reads have retired (platform-checked via ring
     * completion). On failure the flush degrades to the inline path. */
    StreamDiagEvent(context, 0x10UL, vertexBytes,
                    BuildSubmitSlot(context)->recordCount);
    if (!Submit(context)) {
        StreamDiagEvent(context, 0x11UL, vertexBytes, 0);
        return FALSE;
    }
    if (!R200PPCPlatformRotateSegment(context, vertexBytes)) {
        StreamDiagEvent(context, 0x14UL, 0, 0);
        return FALSE;
    }
    StreamDiagEvent(context, 0x15UL, context->segment.info.Id,
                    (ULONG)context->segment.info.GpuAddress);
    return TRUE;
#else
    struct Radeon3DSegment next;
    struct SubmitSlot *flown = NULL;
    ULONG index;

    StreamDiagEvent(context, 0x10UL, vertexBytes,
                    BuildSubmitSlot(context)->recordCount);
    if (!Submit(context)) {
        StreamDiagEvent(context, 0x11UL, vertexBytes, 0);
        return FALSE;
    }
    for (index = 0; index < SUBMIT_SLOT_COUNT; ++index) {
        if (context->submitSlots[index].inFlight) {
            flown = &context->submitSlots[index];
            break;
        }
    }
    next.Size = sizeof(next);
    if (!Radeon3DAllocSegment(context->device, SEGMENT_BYTES, &next) ||
        next.Version != RADEON3D_SEGMENT_VERSION) {
        StreamDiagEvent(context, 0x14UL, next.Version, 0);
        /* Keep the old segment valid and active: this flush degrades to
         * the inline path and smaller draws may still fit. */
        return FALSE;
    }
    StreamDiagEvent(context, 0x15UL, next.Id, (ULONG)next.GpuAddress);
#if R200_ASYNC_ROTATION
    ReapDeferredSegments(context);
#endif
    if (!flown) {
        /* Nothing outstanding: the old segment has no readers left. */
        (void)Radeon3DFreeSegment(context->device,
                                  context->segment.info.Id);
    } else if (flown->deviceEpoch != context->deviceEpoch) {
        /* A recovery raced the submit: the old segment died with its
         * epoch, nothing to free. */
    } else {
#if R200_ASYNC_ROTATION
        if (context->deferredSegmentCount < R200_DEFERRED_SEGMENT_MAX) {
            struct DeferredSegment *entry =
                &context->deferredSegments[context->deferredSegmentCount++];
            entry->segmentId = context->segment.info.Id;
            entry->fence = flown->fence;
            entry->deviceEpoch = context->deviceEpoch;
        } else
#endif
        {
            /* Ring full (or async disabled): retire this one fence now. */
            if (!WaitSubmitSlot(context, flown, SUBMIT_WAIT_DRAIN)) {
                /* Recovery dropped every segment of the dead epoch,
                 * including the freshly allocated one. */
                StreamDiagEvent(context, 0x12UL, vertexBytes, 0);
                return FALSE;
            }
            (void)Radeon3DFreeSegment(context->device,
                                      context->segment.info.Id);
        }
    }
    context->segment.info = next;
    context->segment.valid = TRUE;
    for (index = 0; index < SUBMIT_SLOT_COUNT; ++index)
        context->submitSlots[index].segmentCursor = 0;
    StreamDiagEvent(context, 0x16UL, next.Id, (ULONG)next.GpuAddress);
    return TRUE;
#endif
}

void InvalidateSubmissionState(struct MiniGLR200Context *context)
{
    ULONG index;
    for (index = 0; index < SUBMIT_SLOT_COUNT; ++index) {
        ResetSubmitSlot(&context->submitSlots[index]);
        /* The next epoch allocates a fresh segment; its write cursors
         * start at zero again (different GpuAddress region, so the
         * fetch-cache constraint is honoured by the reallocation). */
        context->submitSlots[index].segmentCursor = 0;
    }
    context->buildSlot = 0;
    context->completedFence = 0;
    /* Called with the device already closed during recovery: the segment
     * died with it and must be re-created for the next epoch. Parked
     * segments died with it too -- drop the entries WITHOUT freeing, the
     * ids mean nothing to the new device. */
    context->segment.valid = FALSE;
    context->deferredSegmentCount = 0;
    if (++context->batchSerial == 0)
        context->batchSerial = 1;
    for (index = 0; index < MAX_TEXTURES; ++index) {
        context->textures[index].queuedBatchSerial = 0;
        context->textures[index].lastUseFence = 0;
        context->textures[index].lastUseDeviceEpoch = 0;
    }
}

BOOL TextureQueued(const struct MiniGLR200Context *context,
                   const struct TextureObject *texture)
{
    const struct SubmitSlot *slot =
        &context->submitSlots[context->buildSlot];
    return slot->recordCount &&
           texture->queuedBatchSerial == context->batchSerial;
}

void MarkTextureQueued(struct MiniGLR200Context *context, GLuint name)
{
    struct SubmitSlot *slot = BuildSubmitSlot(context);
    struct TextureObject *texture;
    if (name >= MAX_TEXTURES)
        return;
    texture = &context->textures[name];
    if (texture->queuedBatchSerial != context->batchSerial) {
        texture->queuedBatchSerial = context->batchSerial;
        if (slot->queuedTextureCount < MAX_TEXTURES)
            slot->queuedTextureNames[slot->queuedTextureCount++] =
                (UWORD)name;
    }
    if (++context->textureUseSerial == 0)
        context->textureUseSerial = 1;
    texture->lastUseSerial = context->textureUseSerial;
}

BOOL RecoverDevice(struct MiniGLR200Context *context)
{
    struct Radeon3DInfo info;
    struct Radeon3DDevice *device;
    ULONG index, targetCount=context->fullscreen
        ? (context->screenBufferCount ? context->screenBufferCount : 2UL) : 1UL;

    dbg_puts("[minigl] RecoverDevice epoch=");
    dbg_u32(context->deviceEpoch);
    dbg_newline();

    Radeon3DClose(context->device);
    context->device=NULL;
    ReapDeferredSurfaces(context);
    InvalidateSubmissionState(context);
    /* Every captured surface handle belongs to the old device. Submitted
     * work is already lost on recovery, so do not retain an unflushable
     * pending snapshot or its vertices across the new device epoch. */
    context->screenVertexCount = 0;
    context->screenCommand = RADEON3D_EXEC_DRAW_TRIANGLES;
    context->pendingDrawValid = FALSE;
    context->pendingSemanticStateSerial = 0;
    for (index=0;index<R200_SCREEN_BUFFERS;++index)
        ZeroMemory(&context->surfaces[index],sizeof(context->surfaces[index]));
    ZeroMemory(&context->depthSurface,sizeof(context->depthSurface));
    for (index=0;index<MAX_TEXTURES;++index) {
        struct TextureObject *texture=&context->textures[index];
        if (texture->bitmap)
            p96FreeBitMap(texture->bitmap);
#if R200_CPEMIT_68K
        if (texture->spareBitmap)
            p96FreeBitMap(texture->spareBitmap);
        texture->spareBitmap=NULL;
        ZeroMemory(&texture->spare,sizeof(texture->spare));
        texture->spareFence=texture->spareEpoch=0;
#endif
        texture->bitmap=NULL; texture->resident=FALSE;
        texture->residentGeneration=0;
        texture->residentDeviceEpoch=0;
        texture->surfaceGeneration=0;
        texture->lastUseFence=0;
        texture->lastUseDeviceEpoch=0;
        ZeroMemory(&texture->surface,sizeof(texture->surface));
    }
    info.Size=sizeof(info);
    device=Radeon3DOpen(RADEON3D_IFACE_VERSION,&info);
    /* Same capability view as context creation (record caps describe the
     * consumer emitter since Radeon9200.chip 0.41); without it the reopen
     * always failed and left the context without a device. */
    info.Caps = Radeon3DRecordCaps(info.Caps);
    if (!device || (info.Caps&REQUIRED_CAPS)!=REQUIRED_CAPS ||
        (context->pixelDepth != 16UL &&
         !(info.Caps & RADEON3D_CAP_COLOR_TARGET_FORMATS))) {
        if (device)
            Radeon3DClose(device);
        return FALSE;
    }
    context->device=device;
    context->radeonGeneration = info.Generation;
    if (++context->deviceEpoch == 0)
        context->deviceEpoch = 1;
    context->batchDwords = info.MaxBatchDwords;
    if (!context->batchDwords || context->batchDwords > MAX_RECORD_DWORDS)
        context->batchDwords = MAX_RECORD_DWORDS;
    BumpSemanticStateSerial(context);
    for (index=0;index<targetCount;++index) {
        struct BitMap *bitmap=context->fullscreen
            ? context->screenBuffers[index]->sb_BitMap : context->bitmap;
        context->surfaces[index].Size=sizeof(context->surfaces[index]);
        if (!Radeon3DImportBitMap(device,bitmap,&context->surfaces[index]) ||
            context->surfaces[index].Format!=context->colorFormat ||
            context->surfaces[index].Width<context->width ||
            context->surfaces[index].Height<context->height)
            goto fail;
    }
    context->radeonCaps = info.Caps;
    context->depthSurface.Size=sizeof(context->depthSurface);
    /* A depth bitmap is re-imported into the new device; service-allocated
     * depth (no bitmap) died with the old device and is allocated again. */
    if (context->depthBitmap) {
        if (!Radeon3DImportBitMap(device,context->depthBitmap,
                                  &context->depthSurface))
            goto fail;
    } else if (!Radeon3DAllocSurface(device,context->width,context->height,
                                     RADEON3D_FORMAT_R5G6B5PC,
                                     &context->depthSurface)) {
        goto fail;
    }
    if (context->depthSurface.Format!=RADEON3D_FORMAT_R5G6B5PC ||
        context->depthSurface.Width<context->width ||
        context->depthSurface.Height<context->height)
        goto fail;
    context->streamSegments =
        (info.Caps & RADEON3D_CAP_STREAM_SEGMENTS) != 0;
    if (context->streamSegments && !EnsureStreamSegment(context))
        context->streamSegments = FALSE;
    return TRUE;
fail:
    Radeon3DClose(device);
    context->device=NULL;
    return FALSE;
}

BOOL WaitSubmitSlot(struct MiniGLR200Context *context,
                    struct SubmitSlot *slot,
                    enum SubmitWaitReason reason)
{
#if R200_PPC_FRONTEND
    ULONG slotIndex = (ULONG)(slot - context->submitSlots);
    ULONG start = 0;
    if (!slot->inFlight)
        return TRUE;
    if (context->perfEnabled) {
        context->perf.fenceWaits++;
        if (reason == SUBMIT_WAIT_BUFFER)
            context->perf.bufferWaits++;
        else if (reason == SUBMIT_WAIT_TEXTURE)
            context->perf.textureWaits++;
        else
            context->perf.drainWaits++;
        start = PerfClock();
    }
    if (!R200PPCPlatformWaitSlot(context, slotIndex)) {
        if (context->perfEnabled) {
            context->perf.waitTicks += PerfClock() - start;
            context->perf.waitFailures++;
        }
        ResetSubmitSlot(slot);
        return FALSE;
    }
    if (context->perfEnabled)
        context->perf.waitTicks += PerfClock() - start;
    ResetSubmitSlot(slot);
    return TRUE;
#else
    ULONG start = 0;

    if (!slot->inFlight)
        return TRUE;
    if (slot->deviceEpoch != context->deviceEpoch) {
        ResetSubmitSlot(slot);
        return TRUE;
    }
    if (Radeon3DTestFence(context->device, slot->fence)) {
        context->completedFence = slot->fence;
        if (context->perfEnabled)
            context->perf.fencePollHits++;
        ResetSubmitSlot(slot);
        return TRUE;
    }
#if R200_CPEMIT_68K
    {
        extern ULONG R68KStatWaits[4];
        R68KStatWaits[reason & 3UL]++;
    }
#endif
    if (context->perfEnabled) {
        context->perf.fenceWaits++;
        if (reason == SUBMIT_WAIT_BUFFER)
            context->perf.bufferWaits++;
        else if (reason == SUBMIT_WAIT_TEXTURE)
            context->perf.textureWaits++;
        else
            context->perf.drainWaits++;
        start = PerfClock();
    }
    if (EgTimedWaitFence(context->device, slot->fence, 1000UL)) {
        context->completedFence = slot->fence;
        if (context->perfEnabled)
            context->perf.waitTicks += PerfClock() - start;
        ResetSubmitSlot(slot);
        return TRUE;
    }
    if (context->perfEnabled) {
        context->perf.waitTicks += PerfClock() - start;
        context->perf.waitFailures++;
    }
    StreamDiagEvent(context, 0x31UL,
                    (ULONG)(slot - context->submitSlots), slot->fence);
    dbg_puts("[minigl] fence wait timeout fence=");
    dbg_hex32(slot->fence);
    dbg_newline();
    {
        ULONG k;
        dbg_puts("[minigl] stalled slot=");
        dbg_u32((ULONG)(slot - context->submitSlots));
        dbg_puts(" build=");
        dbg_u32(context->buildSlot);
        for (k = 0; k < SUBMIT_SLOT_COUNT; ++k) {
            dbg_puts(" s");
            dbg_u32(k);
            dbg_puts(":inflight=");
            dbg_u32(context->submitSlots[k].inFlight);
            dbg_puts(",fence=");
            dbg_hex32(context->submitSlots[k].fence);
        }
        dbg_newline();
        for (k = 0; k < SUBMIT_SLOT_COUNT; ++k)
            CpDumpStalledSlot(context, k);
    }
    (void)RecoverDevice(context);
    return FALSE;
#endif
}

BOOL WaitAllSubmissions(struct MiniGLR200Context *context)
{
    ULONG index;
    for (index = 0; index < SUBMIT_SLOT_COUNT; ++index)
        if (!WaitSubmitSlot(context, &context->submitSlots[index],
                            SUBMIT_WAIT_DRAIN))
            return FALSE;
    return TRUE;
}


#if R200_DUMP_FIRST_BATCHES
/* Temporary diagnostics: dump the first two submit batches (records and,
 * for streaming commits, the segment vertex bytes) so the first-batch
 * loss can be attributed to the library, the service, or the card. */
static void DumpBatchFile(struct MiniGLR200Context *context,
                          struct SubmitSlot *slot, ULONG batchIndex)
{
    extern struct DosLibrary *DOSBase;
    static const char *paths[8] = { "T:r200_batch1.bin", "T:r200_batch2.bin",
        "T:r200_batch3.bin", "T:r200_batch4.bin", "T:r200_batch5.bin",
        "T:r200_batch6.bin", "T:r200_batch7.bin", "T:r200_batch8.bin" };
    BPTR file;
    ULONG header[6];

    if (batchIndex < 1UL || batchIndex > 8UL || !DOSBase || !slot)
        return;
    file = Open((STRPTR)paths[batchIndex - 1UL], MODE_NEWFILE);
    if (!file)
        return;
    header[0] = 0x52324231UL; /* 'R2B1' */
    header[1] = batchIndex;
    header[2] = slot->recordCount;
    header[3] = slot->commitMode;
    header[4] = slot->segmentCursor;
    header[5] = slot->drawCount;
    (void)Write(file, header, sizeof(header));
    if (slot->recordCount)
        (void)Write(file, slot->records, slot->recordCount * sizeof(ULONG));
    if (slot->commitMode && slot->segmentCursor && context->segment.valid)
        (void)Write(file, (APTR)((ULONG)context->segment.info.CpuAddress +
                                 context->buildSlot * SEGMENT_HALF_BYTES),
                    slot->segmentCursor);
    Close(file);
}
#endif

/* Temporary diagnostics: capture every rejected commit batch (records,
 * offset table, submit-slot scalars and segment geometry) so a service
 * stage rejection can be attributed offline. Rotates over four files. */
static void DumpFailBatch(struct MiniGLR200Context *context,
                          struct SubmitSlot *slot)
{
    extern struct DosLibrary *DOSBase;
    static const char *paths[4] = { "T:r200_failbatch1.bin",
        "T:r200_failbatch2.bin", "T:r200_failbatch3.bin",
        "T:r200_failbatch4.bin" };
    static ULONG failDumpCount;
    BPTR file;
    ULONG header[12];
    ULONG batchIndex;

    ++failDumpCount;
    batchIndex = ((failDumpCount - 1UL) & 3UL);
    if (!DOSBase || !slot)
        return;
    file = Open((STRPTR)paths[batchIndex], MODE_NEWFILE);
    if (!file)
        return;
    header[0] = 0x52324631UL; /* 'R2F1' */
    header[1] = failDumpCount;
    header[2] = slot->recordCount;
    header[3] = slot->drawCount;
    header[4] = slot->segmentCursor;
    header[5] = context->buildSlot;
    header[6] = context->segment.info.Id;
    header[7] = context->segment.info.Bytes;
    header[8] = (ULONG)context->segment.info.GpuAddress;
    header[9] = slot->lastDrawOffset;
    header[10] = slot->lastDrawHeaderDwords;
    header[11] = SEGMENT_HALF_BYTES;
    (void)Write(file, header, sizeof(header));
    if (slot->recordCount)
        (void)Write(file, slot->records, slot->recordCount * sizeof(ULONG));
    if (slot->drawCount)
        (void)Write(file, slot->vertexOffsets,
                    slot->drawCount * sizeof(ULONG));
    Close(file);
}

#if R200_PPC_FRONTEND && MGLPPC_PROFILE
/* Profile builds: who forces non-empty submits (return addresses relative
 * to Submit itself, mapped to source lines with the warpelf symbols). */
#define SUBMIT_CALLER_SLOTS 24UL
static ULONG SubmitCallerAddr[SUBMIT_CALLER_SLOTS];
static ULONG SubmitCallerCount[SUBMIT_CALLER_SLOTS];
static ULONG SubmitCallerOverflow;

static void SubmitCallerNote(ULONG address)
{
    ULONG i;

    for (i = 0; i < SUBMIT_CALLER_SLOTS; ++i) {
        if (!SubmitCallerCount[i])
            SubmitCallerAddr[i] = address;
        if (SubmitCallerAddr[i] == address) {
            ++SubmitCallerCount[i];
            return;
        }
    }
    ++SubmitCallerOverflow;
}

/* Entry i: returns its count and stores the caller's offset from Submit;
 * index SUBMIT_CALLER_SLOTS returns the overflow count. */
ULONG R200SubmitCallerGet(ULONG index, ULONG *offset);
ULONG R200SubmitCallerGet(ULONG index, ULONG *offset)
{
    if (index >= SUBMIT_CALLER_SLOTS)
        return SubmitCallerOverflow;
    *offset = SubmitCallerAddr[index] - (ULONG)Submit;
    return SubmitCallerCount[index];
}
#endif

BOOL Submit(struct MiniGLR200Context *context)
{
#if R200_PPC_FRONTEND
    struct SubmitSlot *slot = BuildSubmitSlot(context);
    struct SubmitSlot *next;
    ULONG currentIndex = context->buildSlot;
    ULONG nextIndex;
    ULONG start = 0;

    if (!slot->recordCount)
        return TRUE;
#if MGLPPC_PROFILE
    SubmitCallerNote((ULONG)__builtin_return_address(0));
#endif
    nextIndex = (currentIndex + 1UL) % SUBMIT_SLOT_COUNT;
    next = &context->submitSlots[nextIndex];
    if (!WaitSubmitSlot(context, next, SUBMIT_WAIT_BUFFER))
        return FALSE;
    ResetSubmitSlot(next);
    if (context->perfEnabled) {
        context->perf.submits++;
        context->perf.asyncSubmits++;
        context->perf.recordDwords += slot->recordCount;
        context->perf.generatedDwords += slot->generatedDwordCount;
        start = PerfClock();
    }
    if (!R200PPCPlatformPublishSlot(context, currentIndex)) {
        if (context->perfEnabled) {
            context->perf.executeTicks += PerfClock() - start;
            context->perf.executeFailures++;
        }
        ResetSubmitSlot(slot);
        return FALSE;
    }
    if (context->perfEnabled)
        context->perf.executeTicks += PerfClock() - start;
    slot->inFlight = TRUE;
    slot->lastDrawValid = FALSE;
    if (++context->batchSerial == 0)
        context->batchSerial = 1;
    context->buildSlot = nextIndex;
    return TRUE;
#else
    struct SubmitSlot *slot = BuildSubmitSlot(context);
    struct SubmitSlot *next;
    ULONG fence = 0, index, nextIndex;
    ULONG start = 0;

    if (!slot->recordCount)
        return TRUE;
    /* Radeon3D's semantic Execute path has one hardware command stream. Keep
     * one fence outstanding while the CPU fills the other immutable record
     * slot, then retire that fence before translating/submitting the next
     * slot. This provides CPU/GPU overlap without the service-side staging
     * alias that occurs when two Execute calls are outstanding at once. */
    nextIndex = (context->buildSlot + 1UL) % SUBMIT_SLOT_COUNT;
    next = &context->submitSlots[nextIndex];
    if (!WaitSubmitSlot(context, next, SUBMIT_WAIT_BUFFER))
        return FALSE;
    ResetSubmitSlot(next);
    if (context->perfEnabled) {
        context->perf.submits++;
        context->perf.asyncSubmits++;
        context->perf.recordDwords += slot->recordCount;
        context->perf.generatedDwords += slot->generatedDwordCount;
        start = PerfClock();
    }
    if (!slot->commitMode && slot->drawCount) {
        static ULONG reports;
        if (reports < 4UL) {
            ++reports;
            dbg_puts("[minigl68k] inline slot with draws=");
            dbg_u32(slot->drawCount);
            dbg_puts(" records=");
            dbg_u32(slot->recordCount);
            dbg_puts(" streamSeg=");
            dbg_u32(context->streamSegments);
            dbg_puts(" segValid=");
            dbg_u32(context->segment.valid);
            dbg_newline();
        }
    }
    if (!CpSubmitSlot(context, slot, &fence)) {
        if (context->perfEnabled) {
            context->perf.executeTicks += PerfClock() - start;
            context->perf.executeFailures++;
        }
        /* The batch is dropped; nothing reached the ring, so the device
         * is fine and must not be recovered (that drops every texture). */
        ResetSubmitSlot(slot);
        return FALSE;
    }
    if (!fence) {
        /* Empty batch: nothing reached the GPU. */
        ResetSubmitSlot(slot);
        return TRUE;
    }
    /* submitted */
    if (context->perfEnabled) {
        context->perf.executeTicks += PerfClock() - start;
    }
#if R200_DUMP_FIRST_BATCHES
    {
        static ULONG dumpedBatches;
        ++dumpedBatches;
        if (dumpedBatches <= 8UL)
            DumpBatchFile(context, slot, dumpedBatches);
    }
#endif
    slot->fence = fence;
    slot->deviceEpoch = context->deviceEpoch;
    slot->inFlight = TRUE;
    slot->lastDrawValid = FALSE;
#if R200_CPEMIT_68K
    context->r68kLastFence = fence;
    context->r68kLastEpoch = context->deviceEpoch;
#endif
    for (index = 0; index < slot->queuedTextureCount; ++index) {
        struct TextureObject *texture =
            &context->textures[slot->queuedTextureNames[index]];
        texture->lastUseFence = fence;
        texture->lastUseDeviceEpoch = context->deviceEpoch;
    }
    if (++context->batchSerial == 0)
        context->batchSerial = 1;

    context->buildSlot = nextIndex;
    return TRUE;
#endif
}

BOOL SubmitAndWait(struct MiniGLR200Context *context)
{
    return Submit(context) && WaitAllSubmissions(context);
}

BOOL WaitTextureUse(struct MiniGLR200Context *context,
                    struct TextureObject *texture)
{
    ULONG index;
    if (!texture->lastUseFence ||
        texture->lastUseDeviceEpoch != context->deviceEpoch)
        return TRUE;
    for (index = 0; index < SUBMIT_SLOT_COUNT; ++index) {
        struct SubmitSlot *slot = &context->submitSlots[index];
        if (slot->inFlight && slot->fence == texture->lastUseFence &&
            slot->deviceEpoch == texture->lastUseDeviceEpoch) {
            if (!WaitSubmitSlot(context, slot, SUBMIT_WAIT_TEXTURE))
                return FALSE;
            break;
        }
    }
    texture->lastUseFence = 0;
    texture->lastUseDeviceEpoch = 0;
    return TRUE;
}

ULONG GeneratedDrawDwords(ULONG vertexCount, BOOL depth,
                          BOOL textured, BOOL textured1, BOOL fog,
                          BOOL perspective)
{
    /* Keep this in step with the register and vertex expansion in the
     * driver's EmitExecuteState/EmitExecuteVertices path. */
    ULONG vertexDwords = 3UL + ((depth || perspective) ? 1UL : 0UL) +
                          (perspective ? 1UL : 0UL) +
                          (textured ? 2UL : 0UL) +
                          (textured1 ? 2UL : 0UL) +
                         (fog ? 1UL : 0UL);

    return 48UL + (depth ? 6UL : 0UL) +
           (perspective ? 12UL : 0UL) +
           (textured ? 16UL : 0UL) +
           (textured1 ? 24UL : 0UL) + (fog ? 2UL : 0UL) +
           vertexCount * vertexDwords;
}

ULONG GeneratedVertexDwords(BOOL depth, BOOL textured, BOOL textured1,
                            BOOL fog, BOOL perspective)
{
    return 3UL + ((depth || perspective) ? 1UL : 0UL) +
           (perspective ? 1UL : 0UL) + (textured ? 2UL : 0UL) +
           (textured1 ? 2UL : 0UL) + (fog ? 1UL : 0UL);
}

ULONG GeneratedHardwareVertexDwords(BOOL textured, BOOL textured1,
                                    BOOL fog, BOOL normals)
{
    /* CP-stream cost per TCL vertex: x,y,z,w and one packed ARGB colour,
     * plus the attributes the service actually emits. Normal vertices
     * insert an XYZ triple after W. Compact records (no unit 1 / fog)
     * end at unit-0 texture coordinates; otherwise the service still
     * drops the zero tail itself, matching this count either way. */
    return 5UL + (textured ? 2UL : 0UL) +
           (textured1 ? 2UL : 0UL) + (fog ? 1UL : 0UL) +
           (normals ? 3UL : 0UL);
}

ULONG GeneratedHardwareDrawDwords(ULONG vertexCount, BOOL depth,
                                   BOOL textured, BOOL textured1, BOOL fog,
                                   BOOL texgen, BOOL normals, ULONG enabledLights)
{
    /* Keep this in step with the TCL expansion in the service: the base
     * register block (48), viewport scalars since TCL is always
     * perspective (12), point and line sizing (4), the TCL input/output
         * register group (40), guard-clip scalars (7), and the MVP upload
          * (21). A content-serial transition can add two HDP register writes
          * (4 dwords). Texgen uploads two texture matrices (21 dwords each).
          * Lighting adds light-model and per-light control registers
         * plus global-ambient/eye/material vector uploads (~100 fixed)
         * and roughly 40 dwords per enabled light block. */
    return 136UL + (depth ? 6UL : 0UL) +
           (textured ? 16UL : 0UL) + (textured1 ? 24UL : 0UL) +
            (fog ? 2UL : 0UL) + (texgen ? 42UL : 0UL) +
           (normals ? 100UL + enabledLights * 40UL : 0UL) +
           vertexCount * GeneratedHardwareVertexDwords(textured, textured1,
                                                       fog, normals);
}

ULONG GeneratedClearDwords(BOOL depth)
{
    return 66UL + (depth ? 12UL : 0UL);
}

#if !R200_PPC_FRONTEND
/*
 * minigl68k.library resident vertex buffers (include/libraries/
 * minigl68k_ext.h, LVO -36). Static geometry lives in Radeon3D segments the
 * client fills once; DrawResident appends a commit-mode indexed draw whose
 * vertex pointer is the resident buffer and whose 16-bit index list goes to
 * an index ring (one half per submit slot). Offsets are relative to the
 * segment pool, so draws over several buffers share one CP batch.
 */
#include <libraries/minigl68k_ext.h>

#define R68K_INDEX_HALF ((RADEON3D_MAX_SEGMENT_BYTES / SUBMIT_SLOT_COUNT) & ~3UL)

static ULONG R68KPoolGpu(struct MiniGLR200Context *context)
{
    return context->cpSegment.GpuAddress -
           context->cpSegment.Id * RADEON3D_MAX_SEGMENT_BYTES;
}

static BOOL R68KEnsureIndexRing(struct MiniGLR200Context *context)
{
    ULONG index;

    if (context->indexRingEpoch == context->deviceEpoch &&
        context->indexRing.CpuAddress)
        return TRUE;
    ZeroMemory(&context->indexRing, sizeof(context->indexRing));
    context->indexRing.Size = sizeof(context->indexRing);
    if (!Radeon3DAllocSegment(context->device, RADEON3D_MAX_SEGMENT_BYTES,
                              &context->indexRing) ||
        !context->indexRing.CpuAddress) {
        ZeroMemory(&context->indexRing, sizeof(context->indexRing));
        return FALSE;
    }
    context->indexRingEpoch = context->deviceEpoch;
    for (index = 0; index < SUBMIT_SLOT_COUNT; ++index)
        context->indexCursor[index] = 0;
    return TRUE;
}

static ULONG R68KResidentAlloc(ULONG bytes, APTR *cpuAddress)
{
    struct MiniGLR200Context *context = CurrentContext();
    ULONG index;

    if (cpuAddress)
        *cpuAddress = NULL;
    if (!context || !context->device || !bytes ||
        bytes > RADEON3D_MAX_SEGMENT_BYTES || !EnsureCpSegment(context))
        return 0;
    for (index = 0; index < R68K_MAX_RESIDENT; ++index)
        if (!context->resident[index].CpuAddress)
            break;
    if (index >= R68K_MAX_RESIDENT)
        return 0;
    ZeroMemory(&context->resident[index], sizeof(context->resident[index]));
    context->resident[index].Size = sizeof(context->resident[index]);
    if (!Radeon3DAllocSegment(context->device, bytes,
                              &context->resident[index]) ||
        !context->resident[index].CpuAddress) {
        ZeroMemory(&context->resident[index], sizeof(context->resident[index]));
        return 0;
    }
    context->residentEpoch[index] = context->deviceEpoch;
    if (cpuAddress)
        *cpuAddress = context->resident[index].CpuAddress;
    return index + 1UL;
}

static void R68KResidentFree(ULONG handle)
{
    struct MiniGLR200Context *context = CurrentContext();
    struct Radeon3DSegment *segment;

    if (!context || !handle || handle > R68K_MAX_RESIDENT)
        return;
    segment = &context->resident[handle - 1UL];
    if (!segment->CpuAddress)
        return;
    /* The GPU may still read it: retire everything first. */
    (void)Submit(context);
    (void)WaitAllSubmissions(context);
    if (context->device &&
        context->residentEpoch[handle - 1UL] == context->deviceEpoch)
        (void)Radeon3DFreeSegment(context->device, segment->Id);
    ZeroMemory(segment, sizeof(*segment));
}

static BOOL R68KDrawResidentCommon(ULONG handle, ULONG byteOffset,
                                   const UWORD *indices, ULONG count,
                                   ULONG indexHandle, ULONG indexOffset);

static ULONG R68KPrepareTextures(void)
{
    struct MiniGLR200Context *context = CurrentContext();
    ULONG index, done = 0;
    if (!context || !context->device || context->insideBegin)
        return 0;
    for (index = 1; index < MAX_TEXTURES; ++index) {
        struct TextureObject *texture = &context->textures[index];
        if (!texture->image || texture->resident || !texture->definedLevels)
            continue;
        if (!EnsureTextureResident(context, texture))
            break;
        ++done;
    }
    return done;
}

static BOOL R68KDrawResident(ULONG handle, ULONG byteOffset,
                             const UWORD *indices, ULONG count)
{
    return R68KDrawResidentCommon(handle, byteOffset, indices, count, 0, 0);
}

static BOOL R68KDrawResidentIndexed(ULONG handle, ULONG byteOffset,
                                    ULONG indexHandle, ULONG indexOffset,
                                    ULONG count)
{
    if (!indexHandle)
        return FALSE;
    return R68KDrawResidentCommon(handle, byteOffset, NULL, count,
                                  indexHandle, indexOffset);
}

static BOOL R68KDrawResidentCommon2(ULONG handle, ULONG byteOffset,
                                   const UWORD *indices, ULONG count,
                                   ULONG indexHandle, ULONG indexOffset);

static BOOL R68KDrawResidentCommon(ULONG handle, ULONG byteOffset,
                                   const UWORD *indices, ULONG count,
                                   ULONG indexHandle, ULONG indexOffset)
{
    struct MiniGLR200Context *context = CurrentContext();
    ULONG t0 = context && context->perfEnabled ? PerfClock() : 0;
    ULONG e0 = CpEmitTicks + CpCopyTicks + CpDispatchTicks;
    ULONG w0 = context ? context->perf.waitTicks : 0;
    BOOL ok = R68KDrawResidentCommon2(handle, byteOffset, indices, count,
                                      indexHandle, indexOffset);
    if (t0) {
        /* front half only: submits and waits inside are counted apart */
        ULONG inner = (CpEmitTicks + CpCopyTicks + CpDispatchTicks - e0) +
                      (context->perf.waitTicks - w0);
        ULONG all = PerfClock() - t0;
        R68KFrontTicks += all > inner ? all - inner : 0;
    }
    return ok;
}

static BOOL R68KDrawResidentCommon2(ULONG handle, ULONG byteOffset,
                                   const UWORD *indices, ULONG count,
                                   ULONG indexHandle, ULONG indexOffset)
{
    struct Radeon3DSegment *indexBuffer = NULL;
    struct MiniGLR200Context *context = CurrentContext();
    struct Radeon3DSegment *buffer;
    struct PendingDrawState *state;
    struct SubmitSlot *slot;
    ULONG headerDwords, generated, indexBytes, index, cursor;
    volatile ULONG *destination;
    ULONG *record;

    if (!context || !context->device || context->insideBegin ||
        !handle || handle > R68K_MAX_RESIDENT ||
        count < (context->r68kNextCommand ? 1UL : 3UL) ||
        count > 65535UL || (byteOffset & 3UL) ||
        (!indices && !indexHandle))
        return FALSE;
    if (indexHandle) {
        if (indexHandle > R68K_MAX_RESIDENT || (indexOffset & 3UL))
            return FALSE;
        indexBuffer = &context->resident[indexHandle - 1UL];
        if (!indexBuffer->CpuAddress ||
            context->residentEpoch[indexHandle - 1UL] != context->deviceEpoch ||
            indexOffset + count * 2UL > indexBuffer->Bytes)
            return FALSE;
    }
    buffer = &context->resident[handle - 1UL];
    if (!buffer->CpuAddress ||
        context->residentEpoch[handle - 1UL] != context->deviceEpoch ||
        byteOffset >= buffer->Bytes)
        return FALSE;
    if (!context->r68kNextCommand)
        count -= count % 3UL;
    indexBytes = indexBuffer ? 0UL : (count * 2UL + 3UL) & ~3UL;
    if (indexBytes > R68K_INDEX_HALF || !EnsureCpSegment(context) ||
        (!indexBuffer && !R68KEnsureIndexRing(context)))
        return FALSE;

    /* Keep the GL order: everything queued before this draw goes first. */
    if (context->screenVertexCount && !FlushScreenVertices(context))
        return FALSE;
    context->screenHardwareTransform = TRUE;
    context->screenProjective = FALSE;
    if (!PrepareScreenAppend(context, context->r68kNextCommand
                                          ? context->r68kNextCommand
                                          : RADEON3D_EXEC_DRAW_TRIANGLES)) {
        context->screenHardwareTransform = FALSE;
        return FALSE;
    }
    context->screenHardwareTransform = FALSE;
    state = &context->pendingDraw;
    context->pendingDrawValid = FALSE;
    headerDwords = state->headerDwords;
    /* Only the compact TCL layout of minigl68k_ext.h. */
    if (!state->drawEnabled || !state->drawRectangleValid ||
        !state->hardwareTransform || state->normalVertex ||
        state->vertexDwords !=
            ((state->header[5] & RADEON3D_DRAW_NO_W)
                 ? (state->textured[0] ? 6UL : 4UL) : 7UL) ||
        !(state->header[5] & RADEON3D_DRAW_NO_W) != !R68K_TCL6 ||
        state->textured[1] || state->fog ||
        !(state->header[5] & RADEON3D_DRAW_COMPACT_VERTEX) ||
        (state->header[5] & (RADEON3D_DRAW_NO_Z | RADEON3D_DRAW_TEXGEN))) {
        static ULONG reports;
        if (reports < 6UL) {
            ++reports;
            dbg_puts("[minigl68k] resident refused: draw=");
            dbg_u32(state->drawEnabled);
            dbg_puts(" rect=");
            dbg_u32(state->drawRectangleValid);
            dbg_puts(" tcl=");
            dbg_u32(state->hardwareTransform);
            dbg_puts(" dwords=");
            dbg_u32(state->vertexDwords);
            dbg_puts(" tex1=");
            dbg_u32(state->textured[1]);
            dbg_puts(" fog=");
            dbg_u32(state->fog);
            dbg_puts(" opts=");
            dbg_hex32(state->header[5]);
            dbg_newline();
        }
        return FALSE;
    }
    generated = GeneratedHardwareDrawDwords(0UL, state->depth,
                                            state->textured[0], FALSE, FALSE,
                                            FALSE, FALSE, 0UL) +
                COMMIT_FETCH_DWORDS + COMMIT_INDEXED_EXTRA_DWORDS;

    slot = BuildSubmitSlot(context);
    if (slot->drawCount &&
        (!slot->commitMode || !slot->residentDraws || slot->stateBatch)) {
        if (!Submit(context))
            return FALSE;
        slot = BuildSubmitSlot(context);
    } else if (slot->recordCount && !slot->commitMode) {
        if (!Submit(context))
            return FALSE;
        slot = BuildSubmitSlot(context);
    }
    if (slot->drawCount >= MAX_SLOT_DRAWS ||
        slot->recordCount + headerDwords > context->batchDwords ||
        slot->generatedDwordCount + generated > context->batchDwords ||
        context->indexCursor[context->buildSlot] + indexBytes >
            R68K_INDEX_HALF) {
        if (!Submit(context))
            return FALSE;
        slot = BuildSubmitSlot(context);
        if (context->indexCursor[context->buildSlot] + indexBytes >
            R68K_INDEX_HALF)
            return FALSE;
    }

    /* A resident batch starts from an empty slot: inline batches can leave
     * a stale drawCount behind (the emitter ignores it for them). */
    if (!slot->residentDraws && !slot->recordCount)
        slot->drawCount = 0;
    if (indexBuffer)
        goto indices_resident;
    /* Indices: little-endian 16-bit pairs in this slot's half. */
    cursor = context->buildSlot * R68K_INDEX_HALF +
             context->indexCursor[context->buildSlot];
    destination = (volatile ULONG *)((UBYTE *)context->indexRing.CpuAddress +
                                     cursor);
    for (index = 0; index + 1UL < count; index += 2UL) {
        ULONG a = indices[index], b = indices[index + 1UL];
        destination[index >> 1] = ((a & 0xffUL) << 24) | ((a & 0xff00UL) << 8) |
                                  ((b & 0xffUL) << 8) | (b >> 8);
    }
    if (count & 1UL) {
        ULONG a = indices[count - 1UL];
        destination[count >> 1] = ((a & 0xffUL) << 24) | ((a & 0xff00UL) << 8);
    }
    (void)destination[(indexBytes >> 2) - 1UL];
    context->indexCursor[context->buildSlot] += indexBytes;
indices_resident:

    if (slot->drawCount != slot->residentDraws) {
        static ULONG reports;
        if (reports < 6UL) {
            ++reports;
            dbg_puts("[minigl68k] slot mismatch draws=");
            dbg_u32(slot->drawCount);
            dbg_puts(" resident=");
            dbg_u32(slot->residentDraws);
            dbg_puts(" records=");
            dbg_u32(slot->recordCount);
            dbg_puts(" commit=");
            dbg_u32(slot->commitMode);
            dbg_puts(" decided=");
            dbg_u32(slot->modeDecided);
            dbg_puts(" slot=");
            dbg_u32(context->buildSlot);
            dbg_newline();
        }
    }
    record = slot->records + slot->recordCount;
    for (index = 0; index < headerDwords; ++index)
        record[index] = state->header[index];
    record[1] = headerDwords;
    record[10] = count;
    slot->vertexOffsets[slot->drawCount] =
        buffer->GpuAddress - R68KPoolGpu(context) + byteOffset;
    slot->indexOffsets[slot->drawCount] = indexBuffer
        ? indexBuffer->GpuAddress - R68KPoolGpu(context) + indexOffset
        : context->indexRing.GpuAddress - R68KPoolGpu(context) + cursor;
    {
        ULONG *entry = slot->streams + slot->drawCount * 6UL;
        if (context->r68kPendingStream) {
            for (index = 0; index < 6UL; ++index)
                entry[index] = context->r68kPendingStream[index];
            slot->hasStreams = TRUE;
        } else
            entry[0] = 0;
    }
    slot->drawCount++;
    slot->recordCount += headerDwords;
    slot->generatedDwordCount += generated;
    slot->commitMode = TRUE;
    slot->modeDecided = TRUE;
    slot->stateBatch = FALSE;
    slot->residentDraws++;
    if (state->textured[0])
        MarkTextureQueued(context, state->textureName[0]);
    if (context->perfEnabled) {
        context->perf.primitives++;
        context->perf.drawRecords++;
        context->perf.submittedVertices += count;
    }
    return TRUE;
}

/* A vertex store in aux VRAM (the 12-segment pool is full): handle
 * 0x100 + n, at most 4 MB minus what depth uses. */
static ULONG R68KStoreAlloc(ULONG bytes, APTR *cpuAddress)
{
    struct MiniGLR200Context *context = CurrentContext();
    ULONG index, rows;

    if (cpuAddress)
        *cpuAddress = NULL;
    if (!context || !context->device || !bytes ||
        !(context->radeonCaps & RADEON3D_CAP_AUX_SURFACES))
        return 0;
    for (index = 0; index < 2UL; ++index)
        if (!context->r68kStore[index].Handle)
            break;
    if (index >= 2UL)
        return 0;
    rows = (bytes + 4095UL) / 4096UL;
    ZeroMemory(&context->r68kStore[index], sizeof(context->r68kStore[index]));
    context->r68kStore[index].Size = sizeof(context->r68kStore[index]);
    if (!Radeon3DAllocSurface(context->device, 1024UL, rows,
                              RADEON3D_FORMAT_B8G8R8A8,
                              &context->r68kStore[index]) ||
        !context->r68kStore[index].CpuAddress ||
        !context->r68kStore[index].GpuAddress) {
        ZeroMemory(&context->r68kStore[index],
                   sizeof(context->r68kStore[index]));
        return 0;
    }
    context->r68kStoreEpoch[index] = context->deviceEpoch;
    if (cpuAddress)
        *cpuAddress = context->r68kStore[index].CpuAddress;
    return 0x100UL + index;
}

/* GPU address of byte offset in a resident buffer or a store; 0: bad */
static ULONG R68KStreamAddress(struct MiniGLR200Context *context,
                               ULONG handle, ULONG offset)
{
    if (handle >= 0x100UL && handle < 0x102UL) {
        struct Radeon3DSurface *store = &context->r68kStore[handle - 0x100UL];
        if (!store->Handle ||
            context->r68kStoreEpoch[handle - 0x100UL] != context->deviceEpoch ||
            offset >= store->Pitch * store->Height || (offset & 3UL))
            return 0;
        return store->GpuAddress + offset;
    }
    if (!handle || handle > R68K_MAX_RESIDENT ||
        !context->resident[handle - 1UL].CpuAddress ||
        context->residentEpoch[handle - 1UL] != context->deviceEpoch ||
        offset >= context->resident[handle - 1UL].Bytes || (offset & 3UL))
        return 0;
    return context->resident[handle - 1UL].GpuAddress + offset;
}

static BOOL R68KDrawStreams(const MGL68KStreamDraw *draw)
{
    struct MiniGLR200Context *context = CurrentContext();
    ULONG stream[6];
    BOOL ok;

    if (!context || !draw || !draw->indexHandle)
        return FALSE;
    stream[0] = R68KStreamAddress(context, draw->posHandle, draw->posOffset);
    stream[1] = draw->posStride;
    stream[2] = R68KStreamAddress(context, draw->colHandle, draw->colOffset);
    stream[3] = draw->colStride;
    stream[4] = R68KStreamAddress(context, draw->texHandle, draw->texOffset);
    stream[5] = draw->texStride;
    if (!stream[0] || !stream[2] || !stream[4] || !stream[1] ||
        !stream[3] || !stream[5] || stream[1] > 64UL || stream[3] > 64UL ||
        stream[5] > 64UL)
        return FALSE;
    /* the interleaved base only has to pass the bounds checks */
    context->r68kPendingStream = stream;
    ok = R68KDrawResidentCommon(draw->indexHandle, 0, NULL, draw->count,
                                draw->indexHandle, draw->indexOffset);
    context->r68kPendingStream = NULL;
    return ok;
}

/* Points (GL_POINTS, current point size; sized points are hardware
 * point sprites) from a resident buffer, indices resident too. */
static BOOL R68KDrawResidentPoints(ULONG handle, ULONG byteOffset,
                                   ULONG indexHandle, ULONG indexOffset,
                                   ULONG count)
{
    struct MiniGLR200Context *context = CurrentContext();
    BOOL ok;

    if (!context || !indexHandle)
        return FALSE;
    context->r68kNextCommand = RADEON3D_EXEC_DRAW_POINTS;
    ok = R68KDrawResidentCommon(handle, byteOffset, NULL, count,
                                indexHandle, indexOffset);
    context->r68kNextCommand = 0;
    return ok;
}

const MGL68KExt R68KExtTable = {
    MGL68K_EXT_VERSION,
    sizeof(MGL68KExt),
    R68KResidentAlloc,
    R68KResidentFree,
    R68KDrawResident,
    R68KDrawResidentIndexed,
    R68KPrepareTextures,
    R68K_TCL6 ? MGL68K_LAYOUT_NO_W : 0UL,
    R68KStoreAlloc,
    R68KDrawStreams,
    R68KDrawResidentPoints
};

/* Context teardown: resident buffers and the index ring. */
void R68KReleaseResident(struct MiniGLR200Context *context)
{
    ULONG index;

    for (index = 0; index < R68K_MAX_RESIDENT; ++index) {
        if (context->resident[index].CpuAddress && context->device &&
            context->residentEpoch[index] == context->deviceEpoch)
            (void)Radeon3DFreeSegment(context->device,
                                      context->resident[index].Id);
        ZeroMemory(&context->resident[index],
                   sizeof(context->resident[index]));
    }
    if (context->indexRing.CpuAddress && context->device &&
        context->indexRingEpoch == context->deviceEpoch)
        (void)Radeon3DFreeSegment(context->device, context->indexRing.Id);
    ZeroMemory(&context->indexRing, sizeof(context->indexRing));
}
#endif
