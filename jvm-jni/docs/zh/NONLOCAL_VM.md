# 托管栈帧与原生 continuation

[English](../en/NONLOCAL_VM.md) | [简体中文](../zh/NONLOCAL_VM.md)

恢复原生寄存器无法执行 Java 栈清理。当两层原生入口都处于桥管理的 JNI 作用域时，
桥可以拦截原生转移，先让 VM 展开托管帧，再恢复原生目标。

## 由 JNI 协调的恢复

同进程夹具装载一个独立 GNU JNI DSO。它链接到 `libc.so.6`，ARM64 制品还链接到
`ld-linux-aarch64.so.1`。它直接使用标准 JNI 接口、
`sigsetjmp`、加固版 `siglongjmp`、`getcontext` 和 `setcontext`。DSO 无需登记恢复回调，
也无需把原生目标交给桥。GNU 钩子记录捕获地址所属的活动作用域。同一作用域的跳转
由 GNU 原生处理，跨到外层时先返回当前边界的检查点。桥的 JNI 表逆序释放 DSO 持有的
数组元素、monitor 和局部引用帧，随后携带本轮独有的私有异常返回 Java。HotSpot 执行
`finally` 并释放 Java monitor。同一异常到达外层 `CallStaticVoidMethod` 后，桥恢复
原 Guest 目标。如果 Java 吞掉或替换该异常，就取消恢复。替换的异常仍交给调用者。
[JNI 异常规则](https://docs.oracle.com/en/java/javase/17/docs/specs/jni/design.html#exceptions-and-error-codes)

回调矩阵覆盖 `CallStaticVoidMethod`、`CallStaticBooleanMethod`、
`CallVoidMethod` 和 `CallObjectMethod` 的可变参数、V 和 A 入口。普通返回路径
核对布尔值和对象身份。每个用例结束后，另一条 Java 线程重新获取两个 Java monitor
和一个 JNI monitor。真机还验证矩阵前后的进程定向信号，以及随后对原版 Snappy 的 JNI 调用。

### 恢复暂停的 Guest 栈

外层 Guest 可以先在独立栈上暂停，再进入 Java 回调。内层原生方法用自己的
`ucontext_t` 保存返回位置，恢复先前暂停的外层 Guest 帧，再从那里切回。
内层原生方法返回后，两层 Java 帧都继续执行，仍持有原 monitor。Java 返回后，
外层 Guest 再次恢复暂停的函数，函数正常结束并沿原来的 `uc_link` 返回。
内外层使用不同的返回缓冲区。

ARM64 的 `makecontext` 可以把空降序栈的初始 SP 设在对齐后的栈顶，即有效区的
末端后一地址。桥仅对新构造上下文的初始 SP 接受这个值。已执行的保存点须在栈内。
嵌套调用再次保存外层暂停帧时，会更新仍然存活的外层记录。目标与活动 Java 栈重叠时，
桥在切换前返回 `EXDEV`，验收单独统计这个拒绝用例。

## 可复现对照

显式选择包含编译器、头文件和 `lib/server/libjvm.so` 的 Linux JDK：

```sh
python3 jvm-jni/tests/nonlocal-vm/run.py --jdk /path/to/reviewed-jdk17
```

复现程序不装载 glibc-worker 或第二套 libc，只嵌入选定 HotSpot 并注册两个普通 native
方法。Java 进入 monitor，调用原生代码，并包含 `finally`。原生代码分别执行正常返回、
抛 Java 异常后返回，或以 `siglongjmp`、`setcontext` 或汇编恢复寄存器直接转移到仍有效的原生检查点。

独立附着的等待线程随后尝试获取同一 monitor；另一个附着线程通过 JVMTI 检查其实际
线程状态。因此失败观测是 `BLOCKED_ON_MONITOR_ENTER`，不是根据一次睡眠超时推测。
解释器和默认执行均在独立子进程运行。被放弃的 VM 通过销毁进程处理，绝不报告为
VM 成功关闭或桥兼容性通过。

选定 JDK17 中，普通返回和 Java 异常对照均执行 `finally`、释放 monitor、让等待线程
继续并销毁 VM；直接原生转移虽然抵达原生目标，却跳过 `finally`，使等待线程阻塞在
monitor。结构化结果和散列写入 `jvm-jni/build/tests/nonlocal-vm/`。该对照显示直接
原生转移对普通 HotSpot 栈帧的影响。

## 项目责任

有效的原生跨域恢复仍是首版要求，包括嵌套转移及桥持有的 JNI 资源清理。
不能仅因跨越 libc 域，就对原本有效的原生目标改为隔离退出。被放弃的后缀不能包含
Java/VM 帧；后缀之外的 Java 调用者必须在恢复后仍然可用。

正常 JNI 回调、原生返回、Java 异常传播、引用、通过 JNI 操作 monitor，以及受支持
路径上的 VM 线程状态，仍属于兼容性责任。桥不能破坏这些路径。原生跳转不是 Java
异常；桥不使它透明执行被跳过 Java 帧中的 `finally` 或释放其中的 monitor。

破坏性原生跳转和可恢复原生上下文仍需不同的生命周期协议。不支持放弃托管帧，不会
取消原生 `siglongjmp`/`setcontext` 的实现要求，也不代表这些内容已经完成。

HotSpot 的 [`JavaCallWrapper`](https://github.com/openjdk/jdk17u/blob/master/src/hotspot/share/runtime/javaCalls.cpp)
正常返回时协调 frame anchor、句柄和线程状态切换。
[JNI 异常契约](https://docs.oracle.com/en/java/javase/17/docs/specs/jni/design.html#exceptions-and-error-codes)
在原生调用返回时传播待处理 Java 异常。两者都没有提供通用的跨托管帧 `setcontext`
恢复接口。
