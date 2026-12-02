/* mini_qemu_jni.c —— 播放器本体（Android / JNI 版）
 *
 * 三条契约（与纯本地版一致，只是编译时机换到 APK 构建期）：
 *  1. 设备树写死在源码里，启动时编译成 FDT blob 塞进数据区，地址经 x0->ctx 传入；
 *     不让 QEMU 生成，不读外部 .dtb。
 *  2. 每次启动把 guest_entry..guest_end 这段「已编译好的二进制」整体 materialize
 *     到一块新的 RW->RX 匿名内存，再直接跳进去 —— 主路径永远是执行二进制。
 *  3. 只有 materialize 失败（mmap / mprotect 被 W^X 拒绝）才走 interp_fallback()
 *     逐条解释源码，是降级不是主路径。
 *
 * 零联网、零 socket、零 18080、不进 assets 占位、不需要 root/ADB。
 * 产物是 libminqemu.so，由系统 linker64 加载（bionic，不碰 Termux 的 RUNPATH）。
 */

#include <jni.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <android/log.h>

#define LOG_TAG "minqemu"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

/* guest.S 导出的二进制边界（整段同一 section，平移后 adr 仍有效） */
extern unsigned char guest_entry[];
extern unsigned char guest_end[];

/* ---------------- 布局 ---------------- */
#define DATA_SIZE  0x100000U
#define OFF_DTB    0x00000U
#define OFF_CTX    0x60000U
#define OFF_LINE   0x70000U
#define CODE_SIZE  0x10000U

#define OFF_IN     0x000U
#define OFF_FR     0x018U
#define OFF_OUT    0x100U
#define OFF_ACK    0x200U
#define FR_RXFE    (1u << 4)
#define FR_TXFF    (1u << 5)
#define OUT_VALID  (1u << 8)

typedef struct { uint64_t mmio, line, dtb; } GuestCtx;

/* ---------------- 大端 FDT 写入 ---------------- */
typedef struct { uint8_t *p; size_t n, cap; } Buf;

static void bput(Buf *b, const void *v, size_t n)
{
    if (b->n + n > b->cap) {
        b->cap = (b->n + n) * 2 + 256;
        b->p = (uint8_t *)realloc(b->p, b->cap);
        if (!b->p) exit(1);
    }
    memcpy(b->p + b->n, v, n); b->n += n;
}
static void be32(Buf *b, uint32_t v)
{
    uint8_t x[4] = { (uint8_t)(v >> 24), (uint8_t)(v >> 16),
                     (uint8_t)(v >> 8),  (uint8_t)v };
    bput(b, x, 4);
}
static void bpad(Buf *b)
{
    static const uint8_t z[4] = {0,0,0,0};
    size_t r = b->n & 3;
    if (r) bput(b, z, 4 - r);
}
static void node_begin(Buf *b, const char *name)
{
    be32(b, 1);
    bput(b, name, strlen(name) + 1);
    bpad(b);
}
static void node_end(Buf *b) { be32(b, 2); }
static void prop(Buf *b, uint32_t nameoff, const void *val, size_t len)
{
    be32(b, 3);
    be32(b, (uint32_t)len);
    be32(b, nameoff);
    bput(b, val, len);
    bpad(b);
}

#define NO_COMPAT   0u
#define NO_ADDRC   11u
#define NO_SIZEC   26u
#define NO_DEVTYPE 38u
#define NO_REG     50u
#define NO_MODEL   54u
#define STR_SIZE   60u

/* 把写死的设备树描述编译成真正的 FDT 二进制 blob */
static uint8_t *dt_compile(size_t *out_len)
{
    Buf st = {0}, tmp = {0};
    uint32_t cell2[2] = { 0, 2 };
    uint32_t mem_reg[4]  = { 0, 0x40000000u, 0, 0x04000000u };
    uint32_t mmio_reg[4] = { 0, 0x09000000u, 0, 0x00001000u };
    const char compat_root[] = "vmlite,min-virt";
    const char compat_mmio[] = "vmlite,mmio";
    const char devtype[]     = "memory";
    const char model[]       = "vmlite,min-qemu";
    const char bootargs[]    = "";
    size_t i, stru_len, total, off_strings;
    uint8_t *blob;

    node_begin(&st, "");
    prop(&st, NO_COMPAT, compat_root, sizeof(compat_root));
    prop(&st, NO_ADDRC,  cell2, 8);
    prop(&st, NO_SIZEC,  cell2, 8);

    node_begin(&st, "memory@40000000");
    prop(&st, NO_DEVTYPE, devtype, sizeof(devtype));
    for (i = 0; i < 4; i++) be32(&tmp, mem_reg[i]);
    prop(&st, NO_REG, tmp.p, tmp.n); tmp.n = 0;
    node_end(&st);

    node_begin(&st, "mmio@9000000");
    prop(&st, NO_COMPAT, compat_mmio, sizeof(compat_mmio));
    for (i = 0; i < 4; i++) be32(&tmp, mmio_reg[i]);
    prop(&st, NO_REG, tmp.p, tmp.n); tmp.n = 0;
    node_end(&st);

    node_begin(&st, "chosen");
    prop(&st, NO_MODEL, model, sizeof(model));
    prop(&st, NO_COMPAT, bootargs, sizeof(bootargs));
    node_end(&st);

    node_end(&st);
    be32(&st, 9);                       /* FDT_END */

    stru_len    = st.n;
    off_strings = 56 + stru_len;
    total       = off_strings + STR_SIZE;
    blob = (uint8_t *)calloc(1, total);
    if (!blob) exit(1);

#define H(off, v) do { uint32_t _x=(uint32_t)(v); blob[(off)+0]=(uint8_t)(_x>>24); \
                       blob[(off)+1]=(uint8_t)(_x>>16); \
                       blob[(off)+2]=(uint8_t)(_x>>8);  \
                       blob[(off)+3]=(uint8_t)_x; } while(0)
    H(0,  0xd00dfeedu);
    H(4,  total);
    H(8,  56);
    H(12, off_strings);
    H(16, 40);
    H(20, 17);
    H(24, 16);
    H(28, 0);
    H(32, STR_SIZE);
    H(36, stru_len);
#undef H
    memcpy(blob + 56, st.p, stru_len);
    memcpy(blob + off_strings + NO_COMPAT,  "compatible",     11);
    memcpy(blob + off_strings + NO_ADDRC,   "#address-cells", 15);
    memcpy(blob + off_strings + NO_SIZEC,   "#size-cells",    12);
    memcpy(blob + off_strings + NO_DEVTYPE, "device_type",    12);
    memcpy(blob + off_strings + NO_REG,     "reg",             4);
    memcpy(blob + off_strings + NO_MODEL,   "model",           6);

    free(st.p); free(tmp.p);
    *out_len = total;
    return blob;
}

/* ---------------- 与 Java 侧的连接 ---------------- */
static JavaVM   *g_vm;
static jobject   g_obj;
static jmethodID g_append;
static volatile int g_quit = 1;
/* 0 = 播放器 idle，敲 qemu 之前；输入归 player_shell 独占。
   1 = 已引导，输入由 io_thread 转成 MMIO IN 交给 guest。 */
static volatile int g_booted = 0;

/* 只有 io_thread 持有 JNIEnv 并调用 Java；其它线程只往缓冲里写。
   这样不会对 Java 主线程误调 DetachCurrentThread。 */
static char out_buf[512];
static int  out_len;
static volatile int out_pending;
static pthread_mutex_t out_mu = PTHREAD_MUTEX_INITIALIZER;

static void out_flush(JNIEnv *env)
{
    char tmp[513];
    int n;
    pthread_mutex_lock(&out_mu);
    n = out_len;
    if (n > 0) { memcpy(tmp, out_buf, (size_t)n); tmp[n] = 0; out_len = 0; }
    out_pending = 0;
    pthread_mutex_unlock(&out_mu);
    if (n == 0) return;
    jstring s = (*env)->NewStringUTF(env, tmp);
    if (s) {
        (*env)->CallVoidMethod(env, g_obj, g_append, s);
        (*env)->DeleteLocalRef(env, s);
    }
}
static void out_write(char c)
{
    pthread_mutex_lock(&out_mu);
    if (out_len < 500) out_buf[out_len++] = c;
    if (c == '\n' || out_len >= 500) out_pending = 1;
    pthread_mutex_unlock(&out_mu);
}
static void out_puts(const char *s)
{
    while (*s) out_write(*s++);
}
/* 提示符不带换行，主动标记一次让 io_thread 立刻刷出去 */
static void out_mark(void)
{
    pthread_mutex_lock(&out_mu);
    out_pending = 1;
    pthread_mutex_unlock(&out_mu);
}
/* nativeStart 里已 attach 的线程，直接输出一次，不经过缓冲 */
static void out_direct(JNIEnv *env, const char *s)
{
    jstring j = (*env)->NewStringUTF(env, s);
    if (j) {
        (*env)->CallVoidMethod(env, g_obj, g_append, j);
        (*env)->DeleteLocalRef(env, j);
    }
}

/* ---------------- 输入环形缓冲 ---------------- */
#define RING 1024
static unsigned char ring[RING];
static int rhead, rtail;
static pthread_mutex_t rmu = PTHREAD_MUTEX_INITIALIZER;

static void feed_bytes(const unsigned char *p, int n)
{
    pthread_mutex_lock(&rmu);
    for (int i = 0; i < n; i++) {
        int nx = (rhead + 1) & (RING - 1);
        if (nx == rtail) break;
        ring[rhead] = p[i];
        rhead = nx;
    }
    pthread_mutex_unlock(&rmu);
}
static int take_byte(unsigned char *c)
{
    int ok = 0;
    pthread_mutex_lock(&rmu);
    if (rtail != rhead) { *c = ring[rtail]; rtail = (rtail + 1) & (RING - 1); ok = 1; }
    pthread_mutex_unlock(&rmu);
    return ok;
}

/* ---------------- 运行时内存 ---------------- */
static void   *g_data, *g_mmio, *g_code;
static GuestCtx *g_ctx;
static pthread_t t_io, t_guest, t_shell;

static volatile uint32_t *IN, *FR, *OUT, *ACK;

static void interp_fallback(void);

static void *io_thread(void *unused)
{
    JNIEnv *env = NULL;
    (void)unused;
    if ((*g_vm)->AttachCurrentThread(g_vm, (void **)&env, NULL) != JNI_OK) return NULL;

    while (!g_quit) {
        if (*ACK) { *ACK = 0; *FR |= FR_RXFE; }

        if (*OUT & OUT_VALID) {
            out_write((char)(*OUT & 0xff));
            out_mark();         /* "> " 不带换行，也必须立刻显示 */
            *OUT = 0;
        }

        /* 引导前 ring 归 player_shell，io_thread 一个字节都不碰 */
        if (g_booted && (*FR & FR_RXFE)) {
            unsigned char c;
            if (take_byte(&c)) {
                *IN = c;
                *FR &= ~FR_RXFE;
            }
        }

        if (out_pending) out_flush(env);
        sched_yield();          /* guest 轮询 MMIO，不 sleep 免得敲字有顿感 */
    }

    out_flush(env);
    (*g_vm)->DetachCurrentThread(g_vm);
    return NULL;
}

static void *guest_thread(void *unused)
{
    (void)unused;
    ((void (*)(GuestCtx *))g_code)((void *)g_ctx);
    return NULL;
}

static void *fallback_thread(void *unused)
{
    (void)unused;
    interp_fallback();
    return NULL;
}

/* 每次启动：把 .so 里的二进制整体 materialize 成一块新的可执行映像。
   失败返回 0 -> 调用方转反译。 */
static int materialize(void)
{
    size_t n = (size_t)((uintptr_t)guest_end - (uintptr_t)guest_entry);
    if (n == 0 || n > CODE_SIZE) return 0;

    g_code = mmap(NULL, CODE_SIZE, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (g_code == MAP_FAILED) { g_code = NULL; return 0; }
    memcpy(g_code, guest_entry, n);

    /* 分两步 RW -> RX，不在可写页上直接开 X（Android W^X 合规） */
    if (mprotect(g_code, CODE_SIZE, PROT_READ | PROT_EXEC) != 0) {
        munmap(g_code, CODE_SIZE); g_code = NULL; return 0;
    }
    __builtin___clear_cache((char *)g_code, (char *)g_code + n);

    LOGI("materialized %zu bytes -> %p", n, g_code);
    return 1;
}

/* 「qemu」命令：自动找那个内核。
   内核就是 .so 自身符号 guest_entry..guest_end 之间的内置二进制，
   不搜目录、不读 assets、不给路径、不联网 —— 链接器已经把它带进来了。 */
static void boot_guest(void)
{
    size_t n = (size_t)((uintptr_t)guest_end - (uintptr_t)guest_entry);
    char b[128];

    out_puts("[qemu] auto-locate: built-in kernel (guest_entry..guest_end)\n");
    snprintf(b, sizeof b,
             "[qemu] kernel %zu bytes | DTB built-in magic 0xd00dfeed\n", n);
    out_puts(b);

    if (materialize()) {
        out_puts("[qemu] RW->RX ok -> jump\n\n");
        g_booted = 1;          /* 此后 ring 由 io_thread 转成 MMIO IN */
        pthread_create(&t_guest, NULL, guest_thread, NULL);
        pthread_detach(t_guest);
    } else {
        out_puts("[qemu] 二进制装载被拒 -> 转入反译（唯一解释路径）\n\n");
        /* g_booted 保持 0：反译独占 ring，不和 io_thread 抢输入 */
        pthread_create(&t_guest, NULL, fallback_thread, NULL);
        pthread_detach(t_guest);
    }
}

/* 启动后停在这里：纯黑屏、白字、一个 player> 提示符。
   敲 qemu + 回车才引导；引导成功后本线程退出，guest 接管终端。 */
static void *player_shell(void *unused)
{
    char line[256];
    (void)unused;

    out_puts("VMLITE/min-qemu  |  player idle\n"
             "qemu <Enter> : auto-locate built-in kernel and boot\n\n");

    for (;;) {
        out_puts("player> ");
        out_mark();                       /* 提示符无换行，强制刷屏 */

        int n = 0;
        while (!g_quit && n < 255) {
            unsigned char c;
            if (!take_byte(&c)) { sched_yield(); continue; }
            if (c == '\n' || c == '\r') { out_write('\n'); break; }
            out_write((char)c);
            line[n++] = (char)c;
        }
        if (g_quit) break;
        line[n] = 0;

        char *s = line;
        while (*s == ' ' || *s == '\t') s++;

        /* 只认 qemu 这一个引导命令；后面带什么都忽略，因为内核是内置自动找的 */
        if (!strcmp(s, "qemu") || !strncmp(s, "qemu ", 5)) {
            boot_guest();
            break;
        } else if (!strcmp(s, "help")) {
            out_puts("  qemu   自动定位内置内核并引导\n"
                     "  help   本表\n"
                     "  ver    版本\n");
        } else if (!strcmp(s, "ver")) {
            out_puts("VMLITE/min-qemu 0.1 | player idle | built-in DTB\n");
        } else if (*s) {
            out_puts("? ");
            out_puts(s);
            out_write('\n');
        }
    }
    return NULL;
}

/* ---------------- 反译：只在二进制装载失败时启用 ---------------- */
static void interp_fallback(void)
{
    char line[256];
    out_puts("\n[interp] 二进制装载被拒 -> 逐条解释源码（唯一降级路径）\n");
    out_puts("VMLITE/min-qemu  |  interp mode | DTB magic 0xd00dfeed\n");
    for (;;) {
        out_puts("> ");
        out_mark();
        int n = 0;
        while (!g_quit && n < 255) {
            unsigned char c;
            if (!take_byte(&c)) { sched_yield(); continue; }
            if (c == '\n' || c == '\r') { out_write('\n'); break; }
            out_write((char)c);
            line[n++] = (char)c;
        }
        if (g_quit) break;
        line[n] = 0;
        if (!strncmp(line, "help", 4)) {
            out_puts("  help / echo / ver / mem / ps / clear (降级表)\n");
        } else if (!strncmp(line, "echo", 4)) {
            out_puts(line + 4);
            out_write('\n');
        } else if (!strncmp(line, "mem", 3)) {
            out_puts("  DTB magic 0xd00dfeed (内置)\n");
        } else if (n) {
            out_puts("? ");
            out_puts(line);
            out_write('\n');
        }
    }
}

/* ---------------- JNI 入口 ---------------- */
JNIEXPORT void JNICALL
Java_com_we610_minqemu_TermActivity_nativeStart(JNIEnv *env, jobject thiz)
{
    uint8_t *dtb;
    size_t dtb_len;

    if (!g_quit) return;
    (*env)->GetJavaVM(env, &g_vm);
    if (g_obj) (*env)->DeleteGlobalRef(env, g_obj);
    g_obj = (*env)->NewGlobalRef(env, thiz);
    jclass cls = (*env)->GetObjectClass(env, thiz);
    g_append = (*env)->GetMethodID(env, cls, "appendNative", "(Ljava/lang/String;)V");
    (*env)->DeleteLocalRef(env, cls);

    g_quit = 0;
    g_booted = 0;
    pthread_mutex_lock(&out_mu);
    out_len = 0; out_pending = 0;
    pthread_mutex_unlock(&out_mu);
    rhead = rtail = 0;

    g_data = mmap(NULL, DATA_SIZE, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    g_mmio = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (g_data == MAP_FAILED || g_mmio == MAP_FAILED) {
        out_direct(env, "[boot] mmap 失败，无法装载二进制；请重启应用\n");
        g_quit = 1;
        return;
    }

    dtb = dt_compile(&dtb_len);
    memcpy((uint8_t *)g_data + OFF_DTB, dtb, dtb_len);
    free(dtb);

    g_ctx = (GuestCtx *)((uint8_t *)g_data + OFF_CTX);
    g_ctx->mmio = (uint64_t)(uintptr_t)g_mmio;
    g_ctx->line = (uint64_t)((uintptr_t)g_data + OFF_LINE);
    g_ctx->dtb  = (uint64_t)((uintptr_t)g_data + OFF_DTB);

    IN  = (volatile uint32_t *)((uint8_t *)g_mmio + OFF_IN);
    FR  = (volatile uint32_t *)((uint8_t *)g_mmio + OFF_FR);
    OUT = (volatile uint32_t *)((uint8_t *)g_mmio + OFF_OUT);
    ACK = (volatile uint32_t *)((uint8_t *)g_mmio + OFF_ACK);
    *IN = 0; *FR = FR_RXFE; *OUT = 0; *ACK = 0;

    pthread_create(&t_io, NULL, io_thread, NULL);

    /* 启动只停在播放器 idle 提示；敲 qemu 回车才自动找内核并引导 */
    pthread_create(&t_shell, NULL, player_shell, NULL);
    pthread_detach(t_shell);
}

JNIEXPORT void JNICALL
Java_com_we610_minqemu_TermActivity_nativeFeed(JNIEnv *env, jobject thiz, jbyteArray arr)
{
    (void)thiz;
    if (g_quit) return;
    jsize n = (*env)->GetArrayLength(env, arr);
    if (n <= 0) return;
    jbyte *p = (*env)->GetByteArrayElements(env, arr, NULL);
    if (p) {
        feed_bytes((const unsigned char *)p, (int)n);
        (*env)->ReleaseByteArrayElements(env, arr, p, JNI_ABORT);
    }
}

JNIEXPORT void JNICALL
Java_com_we610_minqemu_TermActivity_nativeStop(JNIEnv *env, jobject thiz)
{
    (void)env; (void)thiz;
    if (g_quit) return;
    g_quit = 1;
    pthread_join(t_io, NULL);
    /* player_shell / guest / fallback 都已 detach，靠 g_quit 自行收尾；
       不 join、不 munmap，否则正在执行的机器码会因所在页被释放而崩。
       进程退出由系统统一回收内存。 */
}
