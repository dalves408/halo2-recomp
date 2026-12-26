/*
 * vk_cmdq: the driver's share of the drawing thread's work, on a thread of its own.
 *
 * Recording a draw into a command buffer costs the drawing thread a quarter of its time on a phone's slow cores
 * (Fire HD 8, 2026-12-26), while other cores idle. With the queue on, each vkCmd* call is written into a ring and
 * a second thread makes the real call, in the same order; so are the begin, the end and the submit of a batch.
 *
 * Rules:
 *  - One thread at a time calls the q_* functions (the drawing thread), as it did vkCmd*.
 *  - A call's arrays are copied, so the caller's may go at once. What the handles name must live until the batch is
 *    done on the GPU: that was the rule before, and the batch is submitted before it can be done.
 *  - A batch's fence is reset by the second thread: ask it only once vkq_submitted() has reached the batch.
 *  - The VkQueue belongs to the second thread while work is waiting: vkq_drain() before using it directly.
 *
 * VKR_CMDQ=1 / 0: on / off. vk_core.c holds the code (VKQ_IMPL); vk_output.c only uses the names.
 */
#ifndef VK_CMDQ_H
#define VK_CMDQ_H
#include <vulkan/vulkan.h>

int  vkq_start(int on);                         /* the thread, once; returns whether the queue is on */
void vkq_set(int on);                           /* between batches only */
void vkq_drain(void);                           /* everything written has been called */
void vkq_wait_submitted(uint64_t serial);
int  vkq_is_submitted(uint64_t serial);
void vkq_begin(VkCommandBuffer c);              /* reset and begin */
void vkq_submit(VkCommandBuffer c, VkQueue q, VkDevice dev, VkFence f, VkSemaphore wait, VkPipelineStageFlags stage,
                VkSemaphore signal, uint64_t serial);
void vkq_procs(PFN_vkCmdPushDescriptorSetKHR push, PFN_vkCmdBeginRenderingKHR br, PFN_vkCmdEndRenderingKHR er);

void VKAPI_CALL q_PushDescriptorSet(VkCommandBuffer c, VkPipelineBindPoint p, VkPipelineLayout l, uint32_t set, uint32_t n,
                                    const VkWriteDescriptorSet *w);
void VKAPI_CALL q_BeginRendering(VkCommandBuffer c, const VkRenderingInfo *ri);
void VKAPI_CALL q_EndRendering(VkCommandBuffer c);
void q_BeginRenderPass(VkCommandBuffer c, const VkRenderPassBeginInfo *bi, VkSubpassContents s);
void q_EndRenderPass(VkCommandBuffer c);
void q_BindDescriptorSets(VkCommandBuffer c, VkPipelineBindPoint p, VkPipelineLayout l, uint32_t first, uint32_t n,
                          const VkDescriptorSet *s, uint32_t nd, const uint32_t *d);
void q_BindPipeline(VkCommandBuffer c, VkPipelineBindPoint p, VkPipeline pipe);
void q_BindIndexBuffer(VkCommandBuffer c, VkBuffer b, VkDeviceSize off, VkIndexType t);
void q_BindVertexBuffers(VkCommandBuffer c, uint32_t first, uint32_t n, const VkBuffer *b, const VkDeviceSize *off);
void q_SetViewport(VkCommandBuffer c, uint32_t first, uint32_t n, const VkViewport *v);
void q_SetScissor(VkCommandBuffer c, uint32_t first, uint32_t n, const VkRect2D *r);
void q_SetBlendConstants(VkCommandBuffer c, const float k[4]);
void q_SetStencilReference(VkCommandBuffer c, VkStencilFaceFlags f, uint32_t r);
void q_Draw(VkCommandBuffer c, uint32_t n, uint32_t ni, uint32_t first, uint32_t fi);
void q_DrawIndexed(VkCommandBuffer c, uint32_t n, uint32_t ni, uint32_t first, int32_t base, uint32_t fi);
void q_Dispatch(VkCommandBuffer c, uint32_t x, uint32_t y, uint32_t z);
void q_ClearAttachments(VkCommandBuffer c, uint32_t n, const VkClearAttachment *a, uint32_t nr, const VkClearRect *r);
void q_ClearColorImage(VkCommandBuffer c, VkImage i, VkImageLayout l, const VkClearColorValue *v, uint32_t n,
                       const VkImageSubresourceRange *r);
void q_ClearDepthStencilImage(VkCommandBuffer c, VkImage i, VkImageLayout l, const VkClearDepthStencilValue *v, uint32_t n,
                              const VkImageSubresourceRange *r);
void q_CopyBuffer(VkCommandBuffer c, VkBuffer s, VkBuffer d, uint32_t n, const VkBufferCopy *r);
void q_CopyBufferToImage(VkCommandBuffer c, VkBuffer s, VkImage d, VkImageLayout l, uint32_t n, const VkBufferImageCopy *r);
void q_CopyImageToBuffer(VkCommandBuffer c, VkImage s, VkImageLayout l, VkBuffer d, uint32_t n, const VkBufferImageCopy *r);
void q_CopyImage(VkCommandBuffer c, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageCopy *r);
void q_BlitImage(VkCommandBuffer c, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageBlit *r,
                 VkFilter f);
void q_ResolveImage(VkCommandBuffer c, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n,
                    const VkImageResolve *r);
void q_FillBuffer(VkCommandBuffer c, VkBuffer b, VkDeviceSize off, VkDeviceSize n, uint32_t v);
void q_PipelineBarrier(VkCommandBuffer c, VkPipelineStageFlags s, VkPipelineStageFlags d, VkDependencyFlags f, uint32_t nm,
                       const VkMemoryBarrier *m, uint32_t nb, const VkBufferMemoryBarrier *b, uint32_t ni,
                       const VkImageMemoryBarrier *i);
void q_BeginQuery(VkCommandBuffer c, VkQueryPool p, uint32_t q, VkQueryControlFlags f);
void q_EndQuery(VkCommandBuffer c, VkQueryPool p, uint32_t q);
void q_ResetQueryPool(VkCommandBuffer c, VkQueryPool p, uint32_t first, uint32_t n);
void q_WriteTimestamp(VkCommandBuffer c, VkPipelineStageFlagBits s, VkQueryPool p, uint32_t q);
VkResult q_QueueWaitIdle(VkQueue q);
VkResult q_QueuePresent(VkQueue q, const VkPresentInfoKHR *pi);

#ifdef VKQ_IMPL
/* ======================================================================== */
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <pthread.h>
#include <time.h>

#define VKQ_SIZE (4u << 20)             /* a power of two: some 4,000 draws */
#define VKQ_KICK (8u << 10)             /* a sleeping thread is woken for this much, or a pass's or batch's end */
enum { Q_PAD, Q_BEGIN, Q_SUBMIT, Q_PUSH, Q_BR, Q_ER, Q_BRP, Q_ERP, Q_BDS, Q_BP, Q_BIB, Q_BVB, Q_VP, Q_SC, Q_BC, Q_SR,
       Q_DRAW, Q_DRAWI, Q_DISP, Q_CA, Q_CCI, Q_CDI, Q_CB, Q_CBI, Q_CIB, Q_CI, Q_BLIT, Q_RES, Q_FILL, Q_BAR, Q_QB, Q_QE,
       Q_QR, Q_TS };
typedef struct { uint32_t op, size; VkCommandBuffer c; } QHead;    /* size: with this header, a multiple of 16 */
_Static_assert(sizeof(QHead) == 16, "record header");

static struct {
    uint8_t *ring;
    int on, started;
    uint64_t w, kicked;                 /* the writer's own copies */
    pthread_mutex_t m;
    pthread_cond_t more, less;
    PFN_vkCmdPushDescriptorSetKHR push;
    PFN_vkCmdBeginRenderingKHR br;
    PFN_vkCmdEndRenderingKHR er;
    _Alignas(64) _Atomic uint64_t head;             /* written up to here */
    _Alignas(64) _Atomic uint64_t tail;             /* called up to here */
    _Atomic uint64_t submitted;
    _Alignas(64) _Atomic int asleep, waiting;
} vkq = { .m = PTHREAD_MUTEX_INITIALIZER, .more = PTHREAD_COND_INITIALIZER, .less = PTHREAD_COND_INITIALIZER };

static inline void q_relax(void)
{
#if defined(__aarch64__)
    __asm__ volatile("yield");
#elif defined(__x86_64__)
    __builtin_ia32_pause();
#endif
}

static void q_kick(void)
{
    vkq.kicked = vkq.w;
    atomic_thread_fence(memory_order_seq_cst);
    if (atomic_load_explicit(&vkq.asleep, memory_order_relaxed)) {
        pthread_mutex_lock(&vkq.m);
        pthread_cond_signal(&vkq.more);
        pthread_mutex_unlock(&vkq.m);
    }
}

/* the writer waits until cond (over tail or submitted) holds */
#define Q_WAIT(cond) do { \
    int spin_; \
    q_kick(); \
    for (spin_ = 0; spin_ < 2000 && !(cond); spin_++) q_relax(); \
    if (!(cond)) { \
        atomic_store(&vkq.waiting, 1); \
        pthread_mutex_lock(&vkq.m); \
        while (!(cond)) { \
            struct timespec t_; \
            clock_gettime(CLOCK_REALTIME, &t_); \
            if ((t_.tv_nsec += 2000000) >= 1000000000) { t_.tv_nsec -= 1000000000; t_.tv_sec++; } \
            pthread_cond_timedwait(&vkq.less, &vkq.m, &t_); \
        } \
        pthread_mutex_unlock(&vkq.m); \
        atomic_store(&vkq.waiting, 0); \
    } \
} while (0)

static void *q_put(uint32_t op, VkCommandBuffer c, size_t bytes)
{
    uint32_t size = (uint32_t)((sizeof(QHead) + bytes + 15) & ~(size_t)15), at = (uint32_t)vkq.w & (VKQ_SIZE - 1);
    uint32_t pad = at + size > VKQ_SIZE ? VKQ_SIZE - at : 0;
    QHead *h;
    if (vkq.w + pad + size - atomic_load_explicit(&vkq.tail, memory_order_acquire) > VKQ_SIZE)
        Q_WAIT(vkq.w + pad + size - atomic_load_explicit(&vkq.tail, memory_order_acquire) <= VKQ_SIZE);
    if (pad) {
        h = (QHead *)(vkq.ring + at);
        h->op = Q_PAD; h->size = pad;
        vkq.w += pad;
        at = 0;
    }
    h = (QHead *)(vkq.ring + at);
    h->op = op; h->size = size; h->c = c;
    vkq.w += size;
    return h + 1;
}
static inline void q_done(void)
{
    atomic_store_explicit(&vkq.head, vkq.w, memory_order_release);
    if (vkq.w - vkq.kicked >= VKQ_KICK) q_kick();
}
/* after a big step the thread should not sleep on what is there */
static inline void q_done_now(void)
{
    atomic_store_explicit(&vkq.head, vkq.w, memory_order_release);
    q_kick();
}

/* ---- the records ---- */
typedef struct { VkQueue q; VkDevice dev; VkFence f; VkSemaphore wait, signal; uint64_t serial; VkPipelineStageFlags stage; } QSubmit;
typedef struct { VkPipelineLayout l; uint32_t point, set, n, pad; } QPush;
typedef struct { uint32_t binding, type; union { VkDescriptorBufferInfo b; VkDescriptorImageInfo i; VkBufferView t; } u; } QWrite;
typedef struct { VkRenderingInfo ri; uint32_t hasd, hass; } QBr;       /* then the attachments: colours, depth, stencil */
typedef struct { VkRenderPassBeginInfo bi; uint32_t s; } QBrp;         /* then the clear values */
typedef struct { VkPipelineLayout l; uint32_t point, first, n, nd; } QBds;
typedef struct { VkPipeline p; uint32_t point; } QBp;
typedef struct { VkBuffer b; VkDeviceSize off; uint32_t t; } QBib;
typedef struct { VkBuffer b; VkDeviceSize off; uint32_t first; } QBvb;
typedef struct { uint32_t a, b, c, d; int32_t e; } QNums;
typedef struct { uint32_t n, nr; } QCa;
typedef struct { VkImage i; uint32_t l, n; union { VkClearColorValue c; VkClearDepthStencilValue d; } v; } QClear;
typedef struct { uint64_t s, d; uint32_t sl, dl, n, f; } QCopy;
typedef struct { VkBuffer b; VkDeviceSize off, n; uint32_t v; } QFill;
typedef struct { uint32_t s, d, f, nm, nb, ni; } QBar;
typedef struct { VkQueryPool p; uint32_t q, n, f; } QQuery;

static void q_run(const QHead *h)
{
    const void *p = h + 1;
    VkCommandBuffer c = h->c;
    switch (h->op) {
    case Q_BEGIN: {
        VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkResetCommandBuffer(c, 0);
        vkBeginCommandBuffer(c, &bi);
        break;
    }
    case Q_SUBMIT: {
        const QSubmit *s = p;
        VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
        if (s->wait) { si.waitSemaphoreCount = 1; si.pWaitSemaphores = &s->wait; si.pWaitDstStageMask = &s->stage; }
        if (s->signal) { si.signalSemaphoreCount = 1; si.pSignalSemaphores = &s->signal; }
        si.commandBufferCount = 1;
        si.pCommandBuffers = &h->c;
        vkEndCommandBuffer(c);
        vkResetFences(s->dev, 1, &s->f);
        if (vkQueueSubmit(s->q, 1, &si, s->f) != VK_SUCCESS) fprintf(stderr, "[VKR] queue submit failed\n");
        atomic_store_explicit(&vkq.submitted, s->serial, memory_order_release);
        break;
    }
    case Q_PUSH: {
        const QPush *u = p;
        const QWrite *q = (const QWrite *)(u + 1);
        static VkWriteDescriptorSet w[256];     /* this thread's only */
        uint32_t i;
        for (i = 0; i < u->n; i++) {
            w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            w[i].dstBinding = q[i].binding;
            w[i].descriptorCount = 1;
            w[i].descriptorType = (VkDescriptorType)q[i].type;
            w[i].pBufferInfo = &q[i].u.b;       /* the type says which one is read */
            w[i].pImageInfo = &q[i].u.i;
            w[i].pTexelBufferView = &q[i].u.t;
        }
        vkq.push(c, (VkPipelineBindPoint)u->point, u->l, u->set, u->n, w);
        break;
    }
    case Q_BR: {
        const QBr *b = p;
        const VkRenderingAttachmentInfo *a = (const VkRenderingAttachmentInfo *)(b + 1);
        VkRenderingInfo ri = b->ri;
        ri.pColorAttachments = a;
        a += ri.colorAttachmentCount;
        ri.pDepthAttachment = b->hasd ? a++ : NULL;
        ri.pStencilAttachment = b->hass ? a : NULL;
        vkq.br(c, &ri);
        break;
    }
    case Q_ER: vkq.er(c); break;
    case Q_BRP: {
        const QBrp *b = p;
        VkRenderPassBeginInfo bi = b->bi;
        bi.pClearValues = (const VkClearValue *)(b + 1);
        vkCmdBeginRenderPass(c, &bi, (VkSubpassContents)b->s);
        break;
    }
    case Q_ERP: vkCmdEndRenderPass(c); break;
    case Q_BDS: {
        const QBds *b = p;
        const VkDescriptorSet *s = (const VkDescriptorSet *)(b + 1);
        vkCmdBindDescriptorSets(c, (VkPipelineBindPoint)b->point, b->l, b->first, b->n, s, b->nd, (const uint32_t *)(s + b->n));
        break;
    }
    case Q_BP: { const QBp *b = p; vkCmdBindPipeline(c, (VkPipelineBindPoint)b->point, b->p); break; }
    case Q_BIB: { const QBib *b = p; vkCmdBindIndexBuffer(c, b->b, b->off, (VkIndexType)b->t); break; }
    case Q_BVB: { const QBvb *b = p; vkCmdBindVertexBuffers(c, b->first, 1, &b->b, &b->off); break; }
    case Q_VP: vkCmdSetViewport(c, 0, 1, p); break;
    case Q_SC: vkCmdSetScissor(c, 0, 1, p); break;
    case Q_BC: vkCmdSetBlendConstants(c, p); break;
    case Q_SR: { const QNums *n = p; vkCmdSetStencilReference(c, n->a, n->b); break; }
    case Q_DRAW: { const QNums *n = p; vkCmdDraw(c, n->a, n->b, n->c, n->d); break; }
    case Q_DRAWI: { const QNums *n = p; vkCmdDrawIndexed(c, n->a, n->b, n->c, n->e, n->d); break; }
    case Q_DISP: { const QNums *n = p; vkCmdDispatch(c, n->a, n->b, n->c); break; }
    case Q_CA: {
        const QCa *a = p;
        const VkClearAttachment *ca = (const VkClearAttachment *)(a + 1);
        vkCmdClearAttachments(c, a->n, ca, a->nr, (const VkClearRect *)(ca + a->n));
        break;
    }
    case Q_CCI: { const QClear *q = p; vkCmdClearColorImage(c, q->i, (VkImageLayout)q->l, &q->v.c, q->n, (const void *)(q + 1)); break; }
    case Q_CDI: { const QClear *q = p; vkCmdClearDepthStencilImage(c, q->i, (VkImageLayout)q->l, &q->v.d, q->n, (const void *)(q + 1)); break; }
#define H(t, v) ((t)(v))
    case Q_CB: { const QCopy *q = p; vkCmdCopyBuffer(c, H(VkBuffer, q->s), H(VkBuffer, q->d), q->n, (const void *)(q + 1)); break; }
    case Q_CBI: { const QCopy *q = p; vkCmdCopyBufferToImage(c, H(VkBuffer, q->s), H(VkImage, q->d), (VkImageLayout)q->dl, q->n, (const void *)(q + 1)); break; }
    case Q_CIB: { const QCopy *q = p; vkCmdCopyImageToBuffer(c, H(VkImage, q->s), (VkImageLayout)q->sl, H(VkBuffer, q->d), q->n, (const void *)(q + 1)); break; }
    case Q_CI: { const QCopy *q = p; vkCmdCopyImage(c, H(VkImage, q->s), (VkImageLayout)q->sl, H(VkImage, q->d), (VkImageLayout)q->dl, q->n, (const void *)(q + 1)); break; }
    case Q_BLIT: { const QCopy *q = p; vkCmdBlitImage(c, H(VkImage, q->s), (VkImageLayout)q->sl, H(VkImage, q->d), (VkImageLayout)q->dl, q->n, (const void *)(q + 1), (VkFilter)q->f); break; }
    case Q_RES: { const QCopy *q = p; vkCmdResolveImage(c, H(VkImage, q->s), (VkImageLayout)q->sl, H(VkImage, q->d), (VkImageLayout)q->dl, q->n, (const void *)(q + 1)); break; }
#undef H
    case Q_FILL: { const QFill *f = p; vkCmdFillBuffer(c, f->b, f->off, f->n, f->v); break; }
    case Q_BAR: {
        const QBar *b = p;
        const VkMemoryBarrier *m = (const VkMemoryBarrier *)(b + 1);
        const VkBufferMemoryBarrier *bb = (const VkBufferMemoryBarrier *)(m + b->nm);
        vkCmdPipelineBarrier(c, b->s, b->d, b->f, b->nm, m, b->nb, bb, b->ni, (const VkImageMemoryBarrier *)(bb + b->nb));
        break;
    }
    case Q_QB: { const QQuery *q = p; vkCmdBeginQuery(c, q->p, q->q, q->f); break; }
    case Q_QE: { const QQuery *q = p; vkCmdEndQuery(c, q->p, q->q); break; }
    case Q_QR: { const QQuery *q = p; vkCmdResetQueryPool(c, q->p, q->q, q->n); break; }
    case Q_TS: { const QQuery *q = p; vkCmdWriteTimestamp(c, (VkPipelineStageFlagBits)q->f, q->p, q->q); break; }
    default: break;
    }
}

static void *q_thread(void *arg)
{
    uint64_t t = 0, h;
    (void)arg;
#if defined(__linux__)
    pthread_setname_np(pthread_self(), "VkRecord");
#endif
    for (;;) {
        int spin;
        for (spin = 0; (h = atomic_load_explicit(&vkq.head, memory_order_acquire)) == t && spin < 1000; spin++) q_relax();
        if (h == t) {
            pthread_mutex_lock(&vkq.m);
            atomic_store(&vkq.asleep, 1);
            atomic_thread_fence(memory_order_seq_cst);
            while ((h = atomic_load(&vkq.head)) == t) pthread_cond_wait(&vkq.more, &vkq.m);
            atomic_store(&vkq.asleep, 0);
            pthread_mutex_unlock(&vkq.m);
        }
        while (t != h) {
            const QHead *r = (const QHead *)(vkq.ring + ((uint32_t)t & (VKQ_SIZE - 1)));
            int big = r->op == Q_SUBMIT;
            t += r->size;
            q_run(r);
            atomic_store_explicit(&vkq.tail, t, memory_order_release);
            if ((big || t == h) && atomic_load(&vkq.waiting)) {
                pthread_mutex_lock(&vkq.m);
                pthread_cond_signal(&vkq.less);
                pthread_mutex_unlock(&vkq.m);
            }
        }
    }
    return NULL;
}

int vkq_start(int on)
{
    pthread_t th;
    if (!on || vkq.started) return vkq.on;
    if (posix_memalign((void **)&vkq.ring, 64, VKQ_SIZE)) { vkq.ring = NULL; return 0; }
    if (pthread_create(&th, NULL, q_thread, NULL)) { free(vkq.ring); vkq.ring = NULL; return 0; }
    pthread_detach(th);
    vkq.started = 1;
    return vkq.on = 1;
}
void vkq_drain(void)
{
    if (!vkq.started) return;
    Q_WAIT(atomic_load_explicit(&vkq.tail, memory_order_acquire) == vkq.w);
}
void vkq_set(int on)
{
    if (!vkq.started || vkq.on == !!on) return;
    vkq_drain();
    vkq.on = !!on;
}
int vkq_is_submitted(uint64_t serial) { return atomic_load_explicit(&vkq.submitted, memory_order_acquire) >= serial; }
void vkq_wait_submitted(uint64_t serial)
{
    if (!vkq_is_submitted(serial)) Q_WAIT(vkq_is_submitted(serial));
}
void vkq_procs(PFN_vkCmdPushDescriptorSetKHR push, PFN_vkCmdBeginRenderingKHR br, PFN_vkCmdEndRenderingKHR er)
{
    vkq.push = push; vkq.br = br; vkq.er = er;
}

/* one call: on this thread with the queue off, else a record. Off, a record is built on the stack and run. */
void vkq_begin(VkCommandBuffer c)
{
    if (!vkq.on) { QHead h = { Q_BEGIN, sizeof h, c }; q_run(&h); return; }
    q_put(Q_BEGIN, c, 0);
    q_done();
}
void vkq_submit(VkCommandBuffer c, VkQueue q, VkDevice dev, VkFence f, VkSemaphore wait, VkPipelineStageFlags stage,
                VkSemaphore signal, uint64_t serial)
{
    QSubmit s = { q, dev, f, wait, signal, serial, stage };
    if (!vkq.on) { struct { QHead h; QSubmit s; } r = { { Q_SUBMIT, sizeof r, c }, s }; q_run(&r.h); return; }
    *(QSubmit *)q_put(Q_SUBMIT, c, sizeof s) = s;
    q_done_now();
}
void VKAPI_CALL q_PushDescriptorSet(VkCommandBuffer c, VkPipelineBindPoint p, VkPipelineLayout l, uint32_t set, uint32_t n,
                                    const VkWriteDescriptorSet *w)
{
    QPush *u;
    QWrite *q;
    uint32_t i;
    if (!vkq.on || n > 256) { vkq_drain(); vkq.push(c, p, l, set, n, w); return; }
    u = q_put(Q_PUSH, c, sizeof *u + n * sizeof *q);
    u->l = l; u->point = p; u->set = set; u->n = n;
    q = (QWrite *)(u + 1);
    for (i = 0; i < n; i++, q++) {
        q->binding = w[i].dstBinding;
        q->type = w[i].descriptorType;
        switch (w[i].descriptorType) {
        case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: q->u.b = *w[i].pBufferInfo; break;
        case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER: case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER: q->u.t = *w[i].pTexelBufferView; break;
        default: q->u.i = *w[i].pImageInfo; break;
        }
    }
    q_done();
}
void VKAPI_CALL q_BeginRendering(VkCommandBuffer c, const VkRenderingInfo *ri)
{
    QBr *b;
    VkRenderingAttachmentInfo *a;
    uint32_t n = ri->colorAttachmentCount;
    if (!vkq.on) { vkq.br(c, ri); return; }
    b = q_put(Q_BR, c, sizeof *b + (n + 2) * sizeof *a);
    b->ri = *ri; b->hasd = ri->pDepthAttachment != NULL; b->hass = ri->pStencilAttachment != NULL;
    a = (VkRenderingAttachmentInfo *)(b + 1);
    if (n) memcpy(a, ri->pColorAttachments, n * sizeof *a);
    a += n;
    if (b->hasd) *a++ = *ri->pDepthAttachment;
    if (b->hass) *a = *ri->pStencilAttachment;
    q_done();
}
void VKAPI_CALL q_EndRendering(VkCommandBuffer c) { if (!vkq.on) { vkq.er(c); return; } q_put(Q_ER, c, 0); q_done_now(); }
void q_BeginRenderPass(VkCommandBuffer c, const VkRenderPassBeginInfo *bi, VkSubpassContents s)
{
    QBrp *b;
    if (!vkq.on) { vkCmdBeginRenderPass(c, bi, s); return; }
    b = q_put(Q_BRP, c, sizeof *b + bi->clearValueCount * sizeof(VkClearValue));
    b->bi = *bi; b->s = s;
    if (bi->clearValueCount) memcpy(b + 1, bi->pClearValues, bi->clearValueCount * sizeof(VkClearValue));
    q_done();
}
void q_EndRenderPass(VkCommandBuffer c) { if (!vkq.on) { vkCmdEndRenderPass(c); return; } q_put(Q_ERP, c, 0); q_done_now(); }
void q_BindDescriptorSets(VkCommandBuffer c, VkPipelineBindPoint p, VkPipelineLayout l, uint32_t first, uint32_t n,
                          const VkDescriptorSet *s, uint32_t nd, const uint32_t *d)
{
    QBds *b;
    if (!vkq.on) { vkCmdBindDescriptorSets(c, p, l, first, n, s, nd, d); return; }
    b = q_put(Q_BDS, c, sizeof *b + n * sizeof *s + nd * sizeof *d);
    b->l = l; b->point = p; b->first = first; b->n = n; b->nd = nd;
    memcpy(b + 1, s, n * sizeof *s);
    if (nd) memcpy((VkDescriptorSet *)(b + 1) + n, d, nd * sizeof *d);
    q_done();
}
void q_BindPipeline(VkCommandBuffer c, VkPipelineBindPoint p, VkPipeline pipe)
{
    QBp *b;
    if (!vkq.on) { vkCmdBindPipeline(c, p, pipe); return; }
    b = q_put(Q_BP, c, sizeof *b); b->p = pipe; b->point = p; q_done();
}
void q_BindIndexBuffer(VkCommandBuffer c, VkBuffer bu, VkDeviceSize off, VkIndexType t)
{
    QBib *b;
    if (!vkq.on) { vkCmdBindIndexBuffer(c, bu, off, t); return; }
    b = q_put(Q_BIB, c, sizeof *b); b->b = bu; b->off = off; b->t = t; q_done();
}
void q_BindVertexBuffers(VkCommandBuffer c, uint32_t first, uint32_t n, const VkBuffer *bu, const VkDeviceSize *off)
{
    uint32_t i;
    if (!vkq.on) { vkCmdBindVertexBuffers(c, first, n, bu, off); return; }
    for (i = 0; i < n; i++) { QBvb *b = q_put(Q_BVB, c, sizeof *b); b->b = bu[i]; b->off = off[i]; b->first = first + i; }
    q_done();
}
/* first is 0 and n is 1 everywhere */
void q_SetViewport(VkCommandBuffer c, uint32_t first, uint32_t n, const VkViewport *v)
{
    if (!vkq.on || first || n != 1) { vkq_drain(); vkCmdSetViewport(c, first, n, v); return; }
    *(VkViewport *)q_put(Q_VP, c, sizeof *v) = *v; q_done();
}
void q_SetScissor(VkCommandBuffer c, uint32_t first, uint32_t n, const VkRect2D *r)
{
    if (!vkq.on || first || n != 1) { vkq_drain(); vkCmdSetScissor(c, first, n, r); return; }
    *(VkRect2D *)q_put(Q_SC, c, sizeof *r) = *r; q_done();
}
void q_SetBlendConstants(VkCommandBuffer c, const float k[4])
{
    if (!vkq.on) { vkCmdSetBlendConstants(c, k); return; }
    memcpy(q_put(Q_BC, c, 16), k, 16); q_done();
}
static void q_nums(uint32_t op, VkCommandBuffer c, uint32_t a, uint32_t b, uint32_t cc, uint32_t d, int32_t e)
{
    QNums n = { a, b, cc, d, e };
    if (!vkq.on) { struct { QHead h; QNums n; } r = { { op, sizeof r, c }, n }; q_run(&r.h); return; }
    *(QNums *)q_put(op, c, sizeof n) = n; q_done();
}
void q_SetStencilReference(VkCommandBuffer c, VkStencilFaceFlags f, uint32_t r) { q_nums(Q_SR, c, f, r, 0, 0, 0); }
void q_Draw(VkCommandBuffer c, uint32_t n, uint32_t ni, uint32_t first, uint32_t fi) { q_nums(Q_DRAW, c, n, ni, first, fi, 0); }
void q_DrawIndexed(VkCommandBuffer c, uint32_t n, uint32_t ni, uint32_t first, int32_t base, uint32_t fi) { q_nums(Q_DRAWI, c, n, ni, first, fi, base); }
void q_Dispatch(VkCommandBuffer c, uint32_t x, uint32_t y, uint32_t z) { q_nums(Q_DISP, c, x, y, z, 0, 0); }
void q_ClearAttachments(VkCommandBuffer c, uint32_t n, const VkClearAttachment *a, uint32_t nr, const VkClearRect *r)
{
    QCa *q;
    if (!vkq.on) { vkCmdClearAttachments(c, n, a, nr, r); return; }
    q = q_put(Q_CA, c, sizeof *q + n * sizeof *a + nr * sizeof *r);
    q->n = n; q->nr = nr;
    memcpy(q + 1, a, n * sizeof *a);
    memcpy((VkClearAttachment *)(q + 1) + n, r, nr * sizeof *r);
    q_done();
}
void q_ClearColorImage(VkCommandBuffer c, VkImage i, VkImageLayout l, const VkClearColorValue *v, uint32_t n,
                       const VkImageSubresourceRange *r)
{
    QClear *q;
    if (!vkq.on) { vkCmdClearColorImage(c, i, l, v, n, r); return; }
    q = q_put(Q_CCI, c, sizeof *q + n * sizeof *r);
    q->i = i; q->l = l; q->n = n; q->v.c = *v; memcpy(q + 1, r, n * sizeof *r); q_done();
}
void q_ClearDepthStencilImage(VkCommandBuffer c, VkImage i, VkImageLayout l, const VkClearDepthStencilValue *v, uint32_t n,
                              const VkImageSubresourceRange *r)
{
    QClear *q;
    if (!vkq.on) { vkCmdClearDepthStencilImage(c, i, l, v, n, r); return; }
    q = q_put(Q_CDI, c, sizeof *q + n * sizeof *r);
    q->i = i; q->l = l; q->n = n; q->v.d = *v; memcpy(q + 1, r, n * sizeof *r); q_done();
}
static void q_copy(uint32_t op, VkCommandBuffer c, uint64_t s, uint32_t sl, uint64_t d, uint32_t dl, uint32_t n, const void *r,
                   size_t each, uint32_t f)
{
    QCopy *q = q_put(op, c, sizeof *q + n * each);
    q->s = s; q->d = d; q->sl = sl; q->dl = dl; q->n = n; q->f = f;
    memcpy(q + 1, r, n * each);
    q_done();
}
void q_CopyBuffer(VkCommandBuffer c, VkBuffer s, VkBuffer d, uint32_t n, const VkBufferCopy *r)
{ if (!vkq.on) vkCmdCopyBuffer(c, s, d, n, r); else q_copy(Q_CB, c, (uint64_t)s, 0, (uint64_t)d, 0, n, r, sizeof *r, 0); }
void q_CopyBufferToImage(VkCommandBuffer c, VkBuffer s, VkImage d, VkImageLayout l, uint32_t n, const VkBufferImageCopy *r)
{ if (!vkq.on) vkCmdCopyBufferToImage(c, s, d, l, n, r); else q_copy(Q_CBI, c, (uint64_t)s, 0, (uint64_t)d, l, n, r, sizeof *r, 0); }
void q_CopyImageToBuffer(VkCommandBuffer c, VkImage s, VkImageLayout l, VkBuffer d, uint32_t n, const VkBufferImageCopy *r)
{ if (!vkq.on) vkCmdCopyImageToBuffer(c, s, l, d, n, r); else q_copy(Q_CIB, c, (uint64_t)s, l, (uint64_t)d, 0, n, r, sizeof *r, 0); }
void q_CopyImage(VkCommandBuffer c, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageCopy *r)
{ if (!vkq.on) vkCmdCopyImage(c, s, sl, d, dl, n, r); else q_copy(Q_CI, c, (uint64_t)s, sl, (uint64_t)d, dl, n, r, sizeof *r, 0); }
void q_BlitImage(VkCommandBuffer c, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageBlit *r,
                 VkFilter f)
{ if (!vkq.on) vkCmdBlitImage(c, s, sl, d, dl, n, r, f); else q_copy(Q_BLIT, c, (uint64_t)s, sl, (uint64_t)d, dl, n, r, sizeof *r, f); }
void q_ResolveImage(VkCommandBuffer c, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n,
                    const VkImageResolve *r)
{ if (!vkq.on) vkCmdResolveImage(c, s, sl, d, dl, n, r); else q_copy(Q_RES, c, (uint64_t)s, sl, (uint64_t)d, dl, n, r, sizeof *r, 0); }
void q_FillBuffer(VkCommandBuffer c, VkBuffer b, VkDeviceSize off, VkDeviceSize n, uint32_t v)
{
    QFill *f;
    if (!vkq.on) { vkCmdFillBuffer(c, b, off, n, v); return; }
    f = q_put(Q_FILL, c, sizeof *f); f->b = b; f->off = off; f->n = n; f->v = v; q_done();
}
/* no barrier here has a pNext chain */
void q_PipelineBarrier(VkCommandBuffer c, VkPipelineStageFlags s, VkPipelineStageFlags d, VkDependencyFlags f, uint32_t nm,
                       const VkMemoryBarrier *m, uint32_t nb, const VkBufferMemoryBarrier *b, uint32_t ni,
                       const VkImageMemoryBarrier *i)
{
    QBar *q;
    uint8_t *p;
    if (!vkq.on) { vkCmdPipelineBarrier(c, s, d, f, nm, m, nb, b, ni, i); return; }
    q = q_put(Q_BAR, c, sizeof *q + nm * sizeof *m + nb * sizeof *b + ni * sizeof *i);
    q->s = s; q->d = d; q->f = f; q->nm = nm; q->nb = nb; q->ni = ni;
    p = (uint8_t *)(q + 1);
    if (nm) memcpy(p, m, nm * sizeof *m);
    p += nm * sizeof *m;
    if (nb) memcpy(p, b, nb * sizeof *b);
    p += nb * sizeof *b;
    if (ni) memcpy(p, i, ni * sizeof *i);
    q_done();
}
static void q_query(uint32_t op, VkCommandBuffer c, VkQueryPool p, uint32_t i, uint32_t n, uint32_t f)
{
    QQuery q = { p, i, n, f };
    if (!vkq.on) { struct { QHead h; QQuery q; } r = { { op, sizeof r, c }, q }; q_run(&r.h); return; }
    *(QQuery *)q_put(op, c, sizeof q) = q; q_done();
}
void q_BeginQuery(VkCommandBuffer c, VkQueryPool p, uint32_t q, VkQueryControlFlags f) { q_query(Q_QB, c, p, q, 0, f); }
void q_EndQuery(VkCommandBuffer c, VkQueryPool p, uint32_t q) { q_query(Q_QE, c, p, q, 0, 0); }
void q_ResetQueryPool(VkCommandBuffer c, VkQueryPool p, uint32_t first, uint32_t n) { q_query(Q_QR, c, p, first, n, 0); }
void q_WriteTimestamp(VkCommandBuffer c, VkPipelineStageFlagBits s, VkQueryPool p, uint32_t q) { q_query(Q_TS, c, p, q, 0, s); }
VkResult q_QueueWaitIdle(VkQueue q) { vkq_drain(); return vkQueueWaitIdle(q); }
VkResult q_QueuePresent(VkQueue q, const VkPresentInfoKHR *pi) { vkq_drain(); return vkQueuePresentKHR(q, pi); }
#endif /* VKQ_IMPL */

/* the renderer's calls go through the queue */
#define vkCmdBeginRenderPass q_BeginRenderPass
#define vkCmdEndRenderPass q_EndRenderPass
#define vkCmdBindDescriptorSets q_BindDescriptorSets
#define vkCmdBindPipeline q_BindPipeline
#define vkCmdBindIndexBuffer q_BindIndexBuffer
#define vkCmdBindVertexBuffers q_BindVertexBuffers
#define vkCmdSetViewport q_SetViewport
#define vkCmdSetScissor q_SetScissor
#define vkCmdSetBlendConstants q_SetBlendConstants
#define vkCmdSetStencilReference q_SetStencilReference
#define vkCmdDraw q_Draw
#define vkCmdDrawIndexed q_DrawIndexed
#define vkCmdDispatch q_Dispatch
#define vkCmdClearAttachments q_ClearAttachments
#define vkCmdClearColorImage q_ClearColorImage
#define vkCmdClearDepthStencilImage q_ClearDepthStencilImage
#define vkCmdCopyBuffer q_CopyBuffer
#define vkCmdCopyBufferToImage q_CopyBufferToImage
#define vkCmdCopyImageToBuffer q_CopyImageToBuffer
#define vkCmdCopyImage q_CopyImage
#define vkCmdBlitImage q_BlitImage
#define vkCmdResolveImage q_ResolveImage
#define vkCmdFillBuffer q_FillBuffer
#define vkCmdPipelineBarrier q_PipelineBarrier
#define vkCmdBeginQuery q_BeginQuery
#define vkCmdEndQuery q_EndQuery
#define vkCmdResetQueryPool q_ResetQueryPool
#define vkCmdWriteTimestamp q_WriteTimestamp
#define vkQueueWaitIdle q_QueueWaitIdle
#define vkQueuePresentKHR q_QueuePresent
#endif
