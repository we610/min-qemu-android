/* guest.S —— 写死在播放器里的「源码」（Android 版）
 *
 * 与纯本地版唯一差别：不再硬编码 0x09000000 / 0x40070000 绝对地址。
 * x0 指向 GuestCtx { u64 mmio_base; u64 line_buf; u64 dtb_addr; }，
 * 由播放器启动时填好。整段位置无关，可被整体 memcpy 到任意 RX 内存后直接跳。
 *
 * MMIO（相对 mmio_base）：
 *   +0x000  IN   低 8 位 = 待读字符
 *   +0x018  FR   bit4=RXFE(1 空)  bit5=TXFF(1 忙)
 *   +0x100  OUT  bit8=有效，低 8 位 = 字符
 *   +0x200  ACK  guest 写 1 = 已取走 IN
 *
 * guest_entry .. guest_end 全部落在 .text 单一 section，保证整体平移后
 * adr/ldr literal 的相对偏移不变。
 */

.section .text
.global guest_entry
.global guest_end

guest_entry:
_start:
    mov  x23, x0                 // 保存 ctx
    ldr  x21, [x23, #0]         // mmio_base
    ldr  x22, [x23, #8]         // line_buf
    ldr  x19, [x23, #16]        // dtb_addr
    adr  x0, s_banner
    bl   puts

loop:
    adr  x0, prompt
    bl   puts
    mov  x0, x22
    bl   readline
    mov  x0, x22
    bl   dispatch
    b    loop

/* ---------- MMIO ---------- */
putc:                            // w0 = 字符
    add  x1, x21, #0x18         // FR
1:  ldr  w2, [x1]
    tbnz w2, #5, 1b             // 等播放器不忙
    orr  w0, w0, #0x100
    add  x3, x21, #0x100        // OUT
    str  w0, [x3]
2:  ldr  w2, [x3]
    tbnz w2, #8, 2b             // 等播放器取走
    ret

getc:
    add  x1, x21, #0x18         // FR
1:  ldr  w2, [x1]
    tbnz w2, #4, 1b             // 等有输入
    ldrb w0, [x21]              // IN (+0)
    add  x4, x21, #0x200        // ACK
    mov  w2, #1
    str  w2, [x4]
    ret

puts:                            // x0 = NUL 结尾串
    mov  x9, x0
    mov  x10, lr
1:  ldrb w0, [x9], #1
    cbz  w0, 2f
    cmp  w0, #10
    b.ne 3f
    mov  w0, #13
    bl   putc
    mov  w0, #10
3:  bl   putc
    b    1b
2:  mov  lr, x10
    ret

puthex:                          // x0 = 64 位值
    mov  x11, lr
    mov  x12, x0
    adr  x0, hexpre
    bl   puts
    mov  x13, #60
4:  lsr  x14, x12, x13
    and  x14, x14, #15
    adr  x15, hextab
    ldrb w0, [x15, x14]
    bl   putc
    subs x13, x13, #4
    b.ge 4b
    mov  w0, #10
    bl   putc
    mov  lr, x11
    ret

readline:                        // x0 = buf
    mov  x9, x0
    mov  x10, #0
    mov  x11, lr
1:  bl   getc
    cmp  w0, #13
    b.eq 2f
    cmp  w0, #10
    b.eq 2f
    cmp  w0, #127
    b.eq 3f
    cmp  w0, #8
    b.eq 3f
    cmp  w0, #32
    b.lt 1b
    cmp  x10, #126
    b.ge 1b
    strb w0, [x9, x10]
    add  x10, x10, #1
    bl   putc
    b    1b
3:  cbz  x10, 1b
    sub  x10, x10, #1
    mov  w0, #8
    bl   putc
    mov  w0, #32
    bl   putc
    mov  w0, #8
    bl   putc
    b    1b
2:  mov  w0, #13
    bl   putc
    mov  w0, #10
    bl   putc
    strb wzr, [x9, x10]
    mov  lr, x11
    ret

streq:                           // x0=a x1=b -> w0=1/0
1:  ldrb w2, [x0], #1
    ldrb w3, [x1], #1
    cmp  w2, w3
    b.ne 2f
    cbz  w2, 3f
    b    1b
2:  mov  w0, #0
    ret
3:  mov  w0, #1
    ret

argof:                           // x0=line x1=cmd -> x0=arg 或 0
    mov  x12, lr
    mov  x13, x0
4:  ldrb w2, [x1], #1
    cbz  w2, 5f
    ldrb w3, [x13], #1
    cmp  w2, w3
    b.ne 6f
    b    4b
5:  ldrb w3, [x13]
    cbz  w3, 7f
    cmp  w3, #32
    b.ne 6f
8:  ldrb w3, [x13], #1
    cmp  w3, #32
    b.eq 8b
    sub  x0, x13, #1
    mov  lr, x12
    ret
7:  mov  x0, x13
    mov  lr, x12
    ret
6:  mov  x0, #0
    mov  lr, x12
    ret

dispatch:                        // x0 = line
    mov  x16, x0
    mov  x17, lr
    ldrb w0, [x16]
    cbz  w0, 9f

    adr  x1, c_help
    mov  x0, x16
    bl   streq
    cbnz w0, d_help
    adr  x1, c_ver
    mov  x0, x16
    bl   streq
    cbnz w0, d_ver
    adr  x1, c_mem
    mov  x0, x16
    bl   streq
    cbnz w0, d_mem
    adr  x1, c_ps
    mov  x0, x16
    bl   streq
    cbnz w0, d_ps
    adr  x1, c_clear
    mov  x0, x16
    bl   streq
    cbnz w0, d_clear

    adr  x1, c_echo
    mov  x0, x16
    bl   argof
    cbz  x0, d_unknown
    bl   puts
    mov  w0, #10
    bl   putc
    b    9f

d_help:   adr x0, s_help;   bl puts; b 9f
d_ver:    adr x0, s_ver;    bl puts; b 9f
d_ps:     adr x0, s_ps;     bl puts; b 9f
d_clear:  adr x0, s_clear;  bl puts; b 9f
d_mem:
    adr  x0, s_mem1
    bl   puts
    mov  x0, x19
    bl   puthex
    adr  x0, s_mem2
    bl   puts
    ldr  w0, [x19]
    rev  w0, w0                 // FDT magic 大端
    bl   puthex
    adr  x0, s_mem3
    bl   puts
    b    9f
d_unknown:
    adr  x0, s_q
    bl   puts
    mov  x0, x16
    bl   puts
    mov  w0, #10
    bl   putc
    adr  x0, s_hint
    bl   puts
9:  mov  lr, x17
    ret

/* ---------- 数据（同一 section，保证整体平移后 adr 仍有效） ---------- */
.align 3
prompt:    .asciz "> "
hexpre:    .asciz "0x"
hextab:    .ascii "0123456789abcdef"
s_banner:  .asciz "\nVMLITE/min-qemu  |  aarch64  |  DTB built-in @ x0\nplayer materialized its binary at boot. no net.\ntype help\n\n"
s_help:    .asciz "  help          this table\n  echo <text>   echo back\n  ver           version\n  mem           DTB addr + FDT magic\n  ps            tasks\n  clear         ANSI clear\n"
s_ver:     .asciz "VMLITE/min-qemu 0.1 | boot-materialized binary | static DTB\n"
s_mem1:    .asciz "  DTB addr         "
s_mem2:    .asciz "  FDT magic        "
s_mem3:    .asciz "  RAM base         guest-relocatable, ctx @ x0\n"
s_ps:      .asciz "  [0] cli  polling MMIO   [1] dtb  static blob\n"
s_clear:   .asciz "\033[2J\033[H"
s_q:       .asciz "? "
s_hint:    .asciz "  type help\n"
c_help:    .asciz "help"
c_ver:     .asciz "ver"
c_mem:     .asciz "mem"
c_ps:      .asciz "ps"
c_clear:   .asciz "clear"
c_echo:    .asciz "echo"

.align 3
guest_end:
.byte 0
