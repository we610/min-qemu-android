# VMLITE/min-qemu · Android 版（纯黑终端）

**能编成 APK**，但不是把上一版 `~/min-qemu/` 原样塞进 Gradle 就完事。这一包是改好的工程。

## 先给路径（每个文件都带，不用去找）

假设解压到 `~/`，**全部绝对路径**：

| 绝对路径 | 是什么 |
|---|---|
| `~/min-qemu-android/README.md` | 本文件 |
| `~/min-qemu-android/build-apk.sh` | **一键出包脚本**（推荐），不用 Gradle/Maven，不撞 429 |
| `~/min-qemu-android/app/src/main/AndroidManifest.xml` | 全屏黑主题、软键盘常显、minSdk 21 |
| `~/min-qemu-android/app/src/main/java/com/we610/minqemu/TermActivity.java` | **纯黑终端 UI** |
| `~/min-qemu-android/app/src/main/cpp/guest.S` | 写死在播放器里的汇编源码（位置无关版） |
| `~/min-qemu-android/app/src/main/cpp/mini_qemu_jni.c` | 播放器本体：内置 DTB、`qemu` 命令装载二进制、自建 MMIO |
| `~/min-qemu-android/app/src/main/cpp/CMakeLists.txt` | CMake（Gradle 备选路线用） |
| `~/min-qemu-android/settings.gradle` | Gradle 备选 |
| `~/min-qemu-android/build.gradle` | Gradle 备选 |
| `~/min-qemu-android/app/build.gradle` | Gradle 备选 |
| `~/min-qemu-android/gradle.properties` | Gradle 备选 |

出包后新增：

| 绝对路径 | 是什么 |
|---|---|
| `~/min-qemu-android/min-qemu.apk` | **最终 APK** |
| `~/min-qemu-android/build-out/lib/arm64-v8a/libminqemu.so` | 源码编出的二进制 |
| `~/min-qemu-android/build-out/dex/classes.dex` | Java 终端 |
| `~/min-qemu-android/debug.keystore` | 本地自签调试证书 |

> `build-apk.sh` 从**自身位置**算路径，从任意目录执行都行，不用 `cd`。开头会先把整张路径表打印一遍。
> 沙盒里原始路径：`/data/workspace/min-qemu-android/` 下同名 11 个文件。

---

## 一、为什么原样编不了（三处硬伤）

| 上一版做法 | Android 上为什么不行 |
|---|---|
| `system("as ... ld ... objcopy")` | APK 沙箱里没有 `as/ld/objcopy`，`system()` 直接失败 |
| `mmap` 后一次 `mprotect(PROT_READ\|WRITE\|EXEC)` | W^X：可写页直接开 X 会被 SELinux 拒 |
| `MAP_FIXED` 硬钉 `0x40000000` / `0x09000000` | app 进程里这些低地址可能被 ART/linker 占，不可靠 |

这一版逐条改掉：

- `guest.S` 不再硬编码任何绝对地址。`x0` 指向 `GuestCtx { mmio, line, dtb }`，地址由播放器运行时填；整段**位置无关**，可以整体搬到任意地址执行。
- 内存分两块：数据区 RW，代码区 **先 RW 写入 → 再 `mprotect(PROT_READ|PROT_EXEC)` 去掉 W**，两步走，合规。
- 所有 MMIO 由播放器自己的线程模拟，不放进 APK 的 assets、不让系统生成任何设备树。

## 二、敲 `qemu` 回车才引导，内核自动找

启动后**不直接进虚拟机**，纯黑屏上只停一个 `player> `。敲 `qemu` + 回车，播放器自己去找那个内核：

```
qemu
 → auto-locate: 内核就是 .so 自身符号 guest_entry..guest_end 之间那段二进制
                 不搜目录、不读 assets、不给路径、不联网
 → 整段 memcpy 到一块新的匿名内存
 → RW -> RX 两步 mprotect
 → __builtin___clear_cache
 → 直接跳进去执行，guest 接管终端出 "> "
```

**「自动找」的意思**：内核是链接器带进 `libminqemu.so` 的，代码按符号边界自己定位，不需要你敲任何路径、不需要文件、不需要 `-kernel` 参数。带参数（`qemu -m 64` 之类）也照样认，参数忽略。

引导前输入归 `player_shell` 独占，引导成功后 `g_booted=1`，输入才由 `io_thread` 转成 MMIO IN，两边不抢字节。

**APK 里做不到字面意义的现场 `as/ld`**（没有汇编器可调用），所以「源码 → 二进制」落在 **NDK 构建期**（`guest.S` 由 clang 集成汇编器编进 so），运行时做的是上面那段「装载成一份新的可执行映像」。主路径永远执行机器码。

只有装载被拒（`mmap` / `mprotect` 失败）才进 `interp_fallback()` 逐条解释源码。**解释仍是降级，不是主路径** —— 跟你定的「不能编译的才算反译」一致。

> 要**字面意义**的「每次启动现场把汇编文本编成机器码」，得在 C 里内置一个迷你 aarch64 汇编器替掉 `as/ld`。能做，但那版更重、这台也没法验；你要我就单独给。

## 三、纯黑终端（你要的界面）

`TermActivity` 里**没有任何控件外观**：

- 整屏 `FrameLayout` `#000000`，`TextView` 黑底 + **纯白字** + `Typeface.MONOSPACE`
- 无按钮、无「上电」、无输入框边框、无标题栏、无 ActionBar、状态栏也全屏隐藏
- 一个 **1×1 全透明、光标不可见** 的 `EditText` 只负责拿软键盘焦点，输入逐字节喂给 native，屏幕上完全看不见它
- 输出只 `append`，自动滚到底；键盘 `stateAlwaysVisible` 常显

打开就是一整屏纯黑，白字：

```
VMLITE/min-qemu  |  player idle
qemu <Enter> : auto-locate built-in kernel and boot

player> 
```

**敲 `qemu` 回车**，屏幕接着出：

```
[qemu] auto-locate: built-in kernel (guest_entry..guest_end)
[qemu] kernel NNNN bytes | DTB built-in magic 0xd00dfeed
[qemu] RW->RX ok -> jump

VMLITE/min-qemu  |  aarch64  |  DTB built-in @ x0
> 
```

之后才敲 guest 命令：`help` / `echo hi` / `ver` / `mem` / `ps` / `clear`。

`mem` 会读回内置 DTB 的 `0xd00dfeed`，证明设备树是写死编译进 RAM 的 blob。
`player> ` 下也认 `help` / `ver`，但只起引导作用的是 `qemu`。

## 四、出 APK（两条路线）

### A 推荐：纯本地手搓，不碰 Gradle/Maven

```bash
ANDROID_HOME=/path/to/android-sdk \
NDK=/path/to/android-ndk-r26d \
bash ~/min-qemu-android/build-apk.sh
```

脚本做六步：`clang --target=aarch64-linux-android21` 编 so → `aapt2 link` → `javac` → `d8` → `zip` 塞 dex/so → `zipalign` + `apksigner`。

**全程不走 `repo.maven.apache.org` / `plugins.gradle.org`，前面那个 429 不会再出现。**

环境变量（脚本里都有检查提示）：

| 变量 | 默认值 |
|---|---|
| `ANDROID_HOME` | 必填，SDK 根目录 |
| `BUILD_TOOLS` | `$ANDROID_HOME/build-tools/34.0.0` |
| `ANDROID_JAR` | `$ANDROID_HOME/platforms/android-34/android.jar` |
| `NDK` | 必填 |
| `TERMUX_CC` | aarch64 宿主回退用的 Termux clang |

⚠️ 你这台是 **aarch64 proot**，官方 NDK 只有 x86_64 宿主包，脚本会检测到并回退到 Termux 原生 `clang`。但 `aapt2` / `d8` / `apksigner` 在 Termux 里不一定齐，**最稳是在任意 x86_64 Linux（云主机也行）上跑这个脚本**，编完只把 `min-qemu.apk` 拷回手机装。

### B 备选：Gradle

```bash
cd ~/min-qemu-android
gradle assembleDebug
```

产物 `~/min-qemu-android/app/build/outputs/apk/debug/app-debug.apk`。这条路要下 AGP 依赖，可能撞 429，所以排在 B。

---

## 五、如实说明（不假装）

- **这台沙盒没有 Android SDK / NDK / javac / aapt2 / jni.h**，所以交的是**完整工程源码，不是 `.apk` 文件**。C 侧做了 `gcc -fsyntax-only` 静态检查，Java / guest.S 的 aarch64 汇编没在这儿实编过；第一次真编译是你在有 SDK 的机器上跑 `build-apk.sh`。
- **不是上游 QEMU 全量源码**，是按你三条契约写的自包含最小播放器：自建 MMIO、内置 DTB、启动期装载二进制、直接执行。
- **minSdk 21 / `--target=aarch64-linux-android21`**：符号集对齐 Android 5，linker 走系统 `/system/bin/linker64`，不碰 Termux 那个 `RUNPATH` 和三十个 so。你测的 7 照装照跑。
- 运行时**零联网**：无 socket、无 18080、无 INTERNET 权限申请、不需要 root/ADB。只有「构建出包」这一步用本地工具链。
- 退出用返回键即可，`onDestroy` 会收掉进程（guest 是无限轮询线程，不 `killProcess` 会残留烧 CPU）。

## 六、跟前面那些的关系

235B 占位 / `NetBridge` / 18080 / `Connection refused` / 429 / meson / 整套 Termux so —— **这一版一个都不参与**。它是独立工程，不依赖仓库、不依赖旧 APK/ELF、不依赖 `~/min-qemu/` 也能编。

上一版纯本地播放器 `~/min-qemu/run.sh` 还留着，跟这份互不冲突：那份在 aarch64 proot 里直接跑，这份装到手机上跑。
