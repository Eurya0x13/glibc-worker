# 信号掩码与等待

[English](../en/SIGNAL_WAITING.md) | [简体中文](../zh/SIGNAL_WAITING.md)

本契约适用于显式启用 native-unwind 服务中的活跃收养 Guest 调用，必须使用匹配 libc。
它保护 Host 保留信号；完整 Guest 异步投递仍未完成。

## 接口行为

收养 Guest 拥有逻辑掩码，暂停的 Host 保留自己的掩码。
Host 保留信号的物理内核掩码采用 Host 位，因此 Guest 修改既不能解除 Host 的屏蔽，
也不能压制未屏蔽的 VM 信号。其余位遵循已有 Guest 掩码适配；原始系统调用绕过它。

| 接口 | 适配 |
| --- | --- |
| `sigsuspend`、`ppoll`、`pselect`、`epoll_pwait`、`epoll_pwait2` | 翻译临时执行掩码，保留暂停 Host 的保留信号位。 |
| `sigtimedwait`、`sigwaitinfo`、`sigwait` | 从可消费集合排除 Host 保留信号；后两者保留原生委托到 `sigtimedwait` 的路径。 |
| `sigpending` | 从 Guest 查询结果隐藏 Host 保留信号，不改变内核队列。 |
| `signalfd` | 创建或更新 Guest 描述符掩码时排除 Host 保留信号。 |

可消费集合不是执行掩码，将 Host 掩码位复制进去反而会授权消费 Host 信号。
只含保留编号的集合变为空集，定时等待保留原生超时/错误行为。
该机制不取出并重造信号：Host 实时信号的负载、发送者信息及 FIFO 顺序留在内核。

跨域传入的已有 Host signalfd 仍使用 Host 创建的掩码。适配器不接管任意描述符，
描述符共享规则仍由调用者定义。

## 掩码事务

`wait-mask.inc` 在屏蔽可捕获信号后保存物理/逻辑掩码，发布临时 Guest 逻辑掩码，
再构造物理系统调用参数，由所属 libc 的已有系统调用原子安装并等待。
正常及错误返回都恢复原有两种掩码，并保留返回值/errno。
如果只修改系统调用参数，Guest 处理器看到的逻辑掩码仍会是旧值。

TLS 中没有指向自动事务记录的指针，因此非局部跳出不会遗留指向该失效栈帧的指针。
所选跳转/上下文接口的掩码语义仍由原生保存/恢复适配决定。
Host 目标跳转通过桥展开协调，不执行被放弃等待包装的正常尾声。

NULL 临时掩码与未绑定 GNU pthread 保留原生路径，包括取消行为。
补丁保留 glibc 的取消包装和超时代码。已审阅路径为 Linux x86_64 和 AArch64 上的 LP64 time64，
不宣称 time32 已验证。

## Host 延迟信道

链接 `glibc_worker::signal_interpose` 并初始化、接管路由后，在启动 VM、创建 Host
signalfd 或接收者前，调用 `signal_channel.h` 中的
`gw_host_signal_channel_enable(notifications, GW_HOST_FAULT_SIGNAL_COUNT)`。
集成者显式提供六个已审阅、未使用的公开 RT 编号；通知编号已有自定义注册或已有 Host
signalfd 时返回
`EBUSY`，运行时不自动选编号，也不静默覆盖处理器。JNI SDK 的 `--host-fault-mask`
用例通过安装后的公开 API 接入匹配的原生恢复服务；普通 SDK 启动不会自动启用。

Guest 执行时需要解屏蔽故障编号，Host 仍保留自己的逻辑掩码。异步故障编号的原始
记录归属于一个载体接收者；普通信号合并并保留第一份 siginfo。私有通知不携带用户
指针，对六个编号进行公开注册返回 `EBUSY`。这不构成 Guest 独立异步投递。

Host 掩码查询、消费等待和描述符接口负责转换私有位。bionic 使用底层 LP64 入口避免
别名递归。Host 的 `sigsuspend`、`ppoll`、`pselect`、`epoll_pwait` 和 `epoll_pwait2`
在信道启用后使用 LP64 内核原子掩码安装。稳定记录与可识别的系统调用 PC/SP 将临时
执行掩码和返回掩码分开，也覆盖用户入口前已经选出的嵌套帧。GNU 取消在设置阶段仍
屏蔽投递时检查，并在正常退休后再检查；用户处理器执行时不保留自动清理记录。
汇编分别保存实际处理器入口掩码与等待返回掩码；Host 处理器看到逻辑 `uc_sigmask`，
有效修改在返回后保持。允许 NULL 掩码的等待会原子地取得当前物理掩码，不对该
快照重新执行输入掩码过滤；`poll` 和 `epoll_wait` 也使用这条受保护路径。
信道未启用时，这些接口仍调用原生后端。
输入过滤遵循所属 libc 的具体接口：bionic 的掩码、poll、select 路径过滤其私有信号，
epoll 则直接传递临时掩码。掩码查询不临时改写掩码；BLOCK/UNBLOCK 先过滤输入，
再与已有位合并，因为原生动作掩码可能已经屏蔽了 libc 私有位。

## Host 等待的透明恢复

启用启动拦截后，`sigsuspend`、`ppoll`、`pselect`、`epoll_pwait`、
`epoll_pwait2` 及其 Bionic LP64 别名、允许 NULL 掩码的形式，都会隐藏仅由
空通知或被忽略的内部通知造成的 `EINTR`。`poll`、`epoll_wait` 和 `select` 共用受保护
实现。真正的 Host 处理器仍保留原生中断，包括在隐藏工作期间或重试间隙进入
的情况。透明重试成功时保留调用者的 errno。

隐藏等待在作出重试决定前保持发布。实际 Host 处理器入口将已发布的隐藏祖先
等待标为可见，包括嵌套等待的情况。普通可见投递仍使用原有系统调用 PC/SP
绑定返回掩码。再次进入原子系统调用前，在屏蔽投递期间检查待取消请求；
有界取消清理负责退休记录并恢复掩码。延迟消费路径的阻塞等待也会重试只有
隐藏通知的中断，不受普通 `SA_RESTART` 策略影响。

整次操作使用同一份单调时钟超时预算，包含隐藏工作耗时。重试时重新计算
剩余时间，不复用内核在处理器进入前写回的余量。采用从原始合法时长中减去
已用时间的方式，不构造可能溢出的绝对截止时间。到期后最后执行一次零时长
就绪检查。毫秒 epoll 等待向上取整剩余时间；负数毫秒超时仍为无限等待。
非法原生超时参数仍原样交给内核校验。参见 Linux
[`ppoll` 与超时处理](https://github.com/torvalds/linux/blob/v6.12/fs/select.c)。

`select` 还通过可变的 `timeval` 回写最后一次系统调用的剩余超时，包括真正
Host 中断之后的余量。输入转换遵循载体的 LP64 libc：GNU 会规范化微秒字段并
在秒数溢出时饱和，Bionic 则拒绝越界微秒。fd 集合仍由内核处理；Linux 在
`EINTR` 时保留输入集合，因此隐藏重试仍等待同一组描述符。管道用例验证六个
基本等待接口重试后的就绪结果及 fd 集合/事件输出。

回归夹具在原子入口前注入空通知，将通知工作延迟到截止时间之后，进入嵌套
等待，并在隐藏工作期间和重试发布后投递真正的 Host 信号。单独的纯原生对照
证明仅设置 `SA_RESTART` 仍会暴露 `EINTR`。夹具验证 Host TLS 下的通知恢复，
不等于生产 Guest 处理器在 Java 执行期间进入的验收。

### VM 启动后的显式等待接入

已有 VM 的启动器可链接 `glibc_worker::signal_interpose`，直接调用
`host_wait.h` 的 LP64 接口。在共享库中嵌入静态制品时，将归档内的
libc 别名设为局部符号。第一次接入睡眠前调用一次
`gw_host_wait_prepare()`，准备原生余量回写使用的私有描述符。

在 Host 调用点使用 `gw_host_poll()`、`gw_host_ppoll()`、
`gw_host_nanosleep()` 和 `gw_host_clock_nanosleep()`。原生 epoll
就绪由 `gw_host_epoll_wait()` 处理，进程私有 futex 可通过
`gw_host_wait_futex()` 使用单调时钟的绝对截止时间。私有 Guest
通知通过认证后，在切到 Guest 前以 Host TLS 调用
`gw_host_wait_guest_signal()`。可能与 Guest 通知重叠的原生 Host
处理器，在正常执行前后配对调用 `gw_host_wait_host_signal_enter()`
和 `gw_host_wait_host_signal_return()`。同一等待收到两类投递时，
Host 的原生 `EINTR` 优先。`ppoll` 临时掩码屏蔽的 Host 信号保持待处理。

只有 Guest 中断时，等待按原预算重试，Guest 处理器耗时计入预算。接口保留
就绪结果、绝对睡眠使用的时钟和截止时间，以及可见中断后相对睡眠的原生余量。
显式接口与启动期拦截共用等待记录和重试实现。启动器可在 VM 运行时接入，
无需安装全进程信号拦截或改写 VM 私有等待调用。

### 阻塞 I/O 与私有系统调用入口

Host 管道 I/O 保留所属 libc 和内核的重启语义。运行时的私有通知使用
`SA_RESTART`。Linux 会重启尚未传输数据的阻塞管道操作，已有进度时则返回已传输
的字节数。这适用于 `read`、`readv`、`write`、`writev`、原生 `fread`
及直接读取管道的系统调用。见
[Linux 管道 I/O](https://github.com/torvalds/linux/blob/v6.12/fs/pipe.c)
和 [GNU libc 原生文件后端](https://github.com/bminor/glibc/blob/glibc-2.41/libio/fileops.c)。

能控制系统调用入口的接入方可以链接 `signal_interpose`，通过 `signal_channel.h`
中的 `gw_host_futex_wait` 等待进程私有 futex。超时参数使用 `CLOCK_MONOTONIC`
的绝对截止时间或 `NULL`，截止时间所在内存须保持可读且不变直至返回。这个非取消
入口只重试确认由该等待上的隐藏通知造成的中断，并沿用原截止时间。真实 Host
处理器仍可使调用返回 `EINTR`。JNI 启动器通过此入口等待 Guest 监督线程就绪及确认
STOP。

[Guest 异步回归](GUEST_ASYNC_ENTRY.md#可复现的原生验证)在收养载体上中断
真实阻塞调用。对照用例表明，直接执行带超时的 futex 等待和设置了 `SO_RCVTIMEO`
的 socket 读取都可能返回 `EINTR`。未接入适配器时保留这种内核行为。统一重试
会延长 socket 超时，也可能重复已经产生副作用的操作。见
[Linux 信号重启处理](https://github.com/torvalds/linux/blob/v6.12/arch/arm64/kernel/signal.c)
和 [socket 超时](https://github.com/torvalds/linux/blob/v6.12/include/net/sock.h)。

### 睡眠接口的原生对照

`signal_sleep_control` 只链接原生线程库，输出 `CONTROL_ONLY`，用于建立睡眠
适配的独立验收条件，不依赖可选的恢复实现。Linux 和 Android ARM64 均确认以下差异：

- `nanosleep` 与相对形式的 `clock_nanosleep` 成功结束时不访问不可写的剩余
  时间指针；中断后需要回写余量时则返回 `EFAULT`。提前校验输出，或用未经
  内核检查的 C 赋值回写，都会改变此行为。
- 相对 hrtimer 睡眠的截止时间在内核有符号纳秒上限处饱和。相同的
  `INT64_MAX` 秒输入，在原始 `ppoll` 系统调用中会得到不同的剩余时间。
  直接用其超时输出作为睡眠余量，会改变合法输入的语义。
- `clock_nanosleep` 直接返回错误码并保留 errno；`nanosleep` 返回 `-1` 并设置
  errno。对照中的两种接口都不会因设置 `SA_RESTART` 而隐藏中断。

发送线程持续发送原生线程信号，直到等待返回，避免用固定延迟假定系统调用
已经进入。不可写输出使用真实 `PROT_NONE` 映射。此对照不涉及 Host/Guest
切换。参见 Linux 的
[`do_nanosleep`、`nanosleep_copyout` 及定时器初始化](https://github.com/torvalds/linux/blob/v6.12/kernel/time/hrtimer.c)
和 [`poll_select_finish`](https://github.com/torvalds/linux/blob/v6.12/fs/select.c)。

### 原生睡眠的透明恢复

启用启动期通道后，公开 LP64 `nanosleep`、`clock_nanosleep`、`usleep` 和
`sleep` 已支持只有隐藏通知时的重试。它们保留原生 `clock_nanosleep` 系统调用，
不替换成 `ppoll`。相对睡眠使用同一截止时间和内核实际饱和后的余量，计入隐藏
工作耗时；绝对睡眠使用原来的时钟和截止时间重试，保留时钟调整规则，并且
不访问余量指针。真正的 Host 处理器保留原生中断。系统调用开始前执行的可见
处理器不会缩短尚未开始的睡眠，即使其后立即发生隐藏通知。
`clock_nanosleep` 保留 errno 并返回错误码；其他入口遵循载体的 LP64 约定。

可识别的汇编解除屏蔽/入口窗口修复了过早通知竞态：在此窗口选中的通知跳过
尚未进入的系统调用，重新计算预算，避免处理通知后反而进入无限等待。
返回掩码捕获保留 Host 处理器的合法修改。对外只发布进程持有的稳定记录。

只有相对睡眠被可见信号中断时才回写余量。内核通过启动期创建并填充的私有
memfd 校验输出，保留 `EFAULT` 和部分拷贝行为，不使用未经检查的 C 写入。
串行拷贝事务屏蔽可捕获信号，不在每次信号中分配资源。该描述符及一页存储
随进程运行时保留，恢复路由器后也不释放。应用不得关闭或替换该描述符；
描述符缺失或身份不符时返回 `ENOTSUP`。无法创建所需 memfd 时启动失败。
这不是通用指针校验接口。

GNU 延迟取消在原生系统调用窗口内生效，进入用户处理器或隐藏工作前恢复原模式。
编译器强制展开清理负责退休等待、恢复掩码，不向 pthread 取消链发布可能被
原生跳转遗弃的自动栈记录。Bionic 没有 `pthread_cancel` 或公开 get/setcontext
API，Android 夹具明确报告这些用例不可用。参见 glibc 的
[取消信号入口](https://github.com/bminor/glibc/blob/glibc-2.41/nptl/pthread_cancel.c)
及 [取消类型发布](https://github.com/bminor/glibc/blob/glibc-2.41/nptl/pthread_setcanceltype.c)。

`signal_sleep_test` 验证原生对照契约，并覆盖隐藏工作、嵌套/可见中断和相对/
绝对时钟。`signal_sleep_lifecycle_test` 通过 `/proc/self/task/TID/syscall`
确认真正进入阻塞系统调用，再验证通知、取消、原生 `siglongjmp`/`setcontext`、
后续睡眠及接收者退出；还在入口重装窗口排入通知。GNU 用例还将活跃睡眠处理器
挂起到独立原生上下文，在那里执行另一轮睡眠，再两次恢复原处理器，最后退休
被中断的睡眠。夹具在所有保存工作返回前持有两套栈，不回收任意保存的上下文。
这些是 Linux x86_64 和
Android ARM64 上的 Host 侧验收，不代表 Java 执行期间独立 Guest 处理器入口，
也不代表通用可保存延续状态的回收已经完成。

## Linux 消费顺序与原子提交

Host 的 `sigtimedwait`、`sigwaitinfo`、`sigwait`、`read`、`readv` 和原生 FILE
读取后端使用相同的逻辑选择规则。符合条件的线程待决队列先于进程共享待决队列；
每个队列中，即使来源是异步包，Linux 也优先选择六个同步故障编号，再按最小编号
选择；其余信号按编号优先，RT 同编号保持 FIFO。已经分配到接收者的延迟包属于线程
待决；这不会倒退内核先前为进程定向信号选择接收者的决定。

延迟包参与选择时，候选集包含其最高优先级私有电平，以及逻辑优先级更高或相同的
原生编号。因此新到的高优先级原生信号仍由内核参与选择。同编号普通线程信号与较早
延迟记录合并，同编号进程共享记录则独立保留；出队后新发送的信号不会被当成重复包
排空。真正的原生 signalfd 提供原生记录布局，包括正故障码；用户态只编码自己保存的
延迟异步元数据。

内核选择、原始包消费与输出转换在短事务中完成，期间屏蔽可捕获信号并暂时禁用取消。
注册写锁将选择与 `SIG_IGN`、动作变更串行化，运行用户处理器前已经释放写锁。
`sigpending` 也在同一事务中取得一致的原生、逻辑快照。忽略代数丢弃较旧的待决工作，
后来恢复处理器也不会复活它；已经提交的输出仍有效。内核选择与逻辑提交共享注册
事务；异步处理器分派使用下述原始编号模型。

每个延迟接收者拥有一个初始空掩码、非阻塞的原生 signalfd，与应用描述符分开，并在
接收者退休时关闭。短暂私有通知让内核校验和复制输出，保留原生 `EFAULT` 消费规则与
当前内核的向量布局规则。原始 iovec 元数据和单记录前缀均在逻辑出队前校验，零 iovec
仍返回原生的零。应用不得关闭、替换或导入运行时自有描述符。普通描述符及未启用信道
的调用保留原生路径。

所属 libc 的零长度读取、等待入口保留取消策略且不消费数据；GNU FILE 的不可取消
读取仍使用原生不可取消入口。真正阻塞发生在事务外的原子 `ppoll` 中，保留
`SA_RESTART`、`EINTR`、返回掩码、期限与 errno。等待记录使用进程自有稳定池，普通
回收为 O(1)，不向 TLS 发布自动栈帧指针；可见信号在执行用户代码前摘除匹配
记录，只有隐藏通知时则保留到重试决定。因此
嵌套读取、原生
`siglongjmp`、GNU `setcontext` 和保存栈的恢复不会留下悬空消费指针或半解码记录。
保存后被摘除的记录及被引用的父记录随进程运行时保留，普通无引用返回会回收记录。
存储页在线程退出后仍归进程所有。这是保守保留策略，不是通用 continuation 回收协议。
消费窗口不再依赖已初始化的跳转拦截器。

## Linux 异步处理器选择

Host 掩码允许延迟故障编号投递前，接收者先将内核电平从私有通知移到原始编号。
影子元数据保留到内核选择完成绑定；较新的同编号原生线程信号与较早记录合并，出队后
新发送的信号仍是独立新实例。因此原始故障编号与普通原生信号都参与内核自身的优先级、
线程及共享队列选择和系统调用重启决策。Guest 返回时先重新映射暂停 Host 的掩码，
再恢复投递。

六个原始故障路由与私有入口采用完整外层内核掩码，先绑定已选出的不可变动作及影子
记录，再暴露逻辑用户动作掩码；普通信号路由保留原生内核掩码。用户掩码、
`SA_NODEFER`、返回掩码及有效 ucontext 修改仍通过公开适配可见。安装 `SIG_IGN`
会由内核清除已提升的原始电平，并使影子元数据失效；已选择的旧帧保留旧动作和元数据，
恢复处理器后新发送的信号属于新代数。退休也先同步已经完成的忽略代数，再判断 `EBUSY`。

此边界依赖已配置的启动掩码、等待拦截。原始系统调用及 libc 私有原子掩码等待绕过
稳定记录，不能宣称可重建其临时执行掩码。这不代表活跃 VM/ART 信号协议兼容，
也不构成独立 Guest 异步队列。

## 描述符与生命周期所有权

Host `signalfd`、bionic `signalfd64`、`read`、`__read_chk`、`readv`、
[原生 stdio 后端](STDIO.md)、复制别名及 `fcntl` 复制命令操作真实内核 OFD。
复制、导入的描述符共享原生掩码与状态标记，每次读取使用读取线程自己的接收者。
新内核允许记录跨 iovec，已测 Android 5.4 内核则在消费前以 `EINVAL` 拒绝该布局。
普通内核记录保持原始字节。

信道启用时，读取检查 `/proc/thread-self/fd` 与 `fdinfo`，覆盖私有 FD 表。没有数字 FD
缓存或需要退休的描述符租约。应用描述符所有者应串行化替换、模式变更与活跃读取。
proc 检查使用有界原始系统调用，在恢复投递前关闭临时描述符；不可检查时返回
`ENOTSUP` 且不消费数据。`poll`、`select`、`epoll_wait` 与掩码等待在检查就绪前只清理
已撤销的通知电平。绕过配置的启动、stdio 适配的原始调用或私有 libc 路径不属于此契约。

`close` 保留原生取消点，不持有元数据事务、写锁或隐藏副本，非局部退出不会退休复用
后的编号。启用、恢复时检查所有存活任务的真实表，包括私有 `files_struct`；保留私有
通知掩码的描述符阻止恢复路由，空掩码不再持有通知编号。

存活接收者有待决工作时，退休返回 `EBUSY`；线程退出只排空自有私有或已提升的内核电平，并丢弃自己的
队列。所有者应等待接收者退出、销毁 VM、关闭或清空含通知位的描述符，并让保存的
continuation 静止，随后在启用线程恢复路由。恢复保留其他 Host 掩码变更。

恢复先快照原生动作，只写入需要改变的项，可恢复失败会回滚所有已完成写入；成功回滚
后路由保持活跃，允许重试。回滚失败、Guest 故障设置部分完成或无法恢复的 stdio 修改，
使后续操作返回终止性 `EIO`：保留代码与状态，拒绝准入和回收，由所有者丢弃进程。
运行时不会自动终止 Host。

## 验证与剩余边界

```sh
python3 core/tests/signal_deferred.py
python3 core/tests/signal_deferred.py --ndk "$ANDROID_NDK_HOME" --serial "$ANDROID_SERIAL"
```

顺序用例将六种消费接口与原始 Linux 选择对照，覆盖混合优先级、线程及共享队列优先级、
普通信号合并、共享同编号记录与 RT FIFO。受控到达发生在候选集构造后；出队后新发送、
不可写输出与原生向量校验各有独立断言。阻塞 read/readv 先观察实际 `ppoll`，再检查
重启、EINTR、嵌套读取和跳向外部的原生跳转。GNU 专用用例覆盖上下文放弃、独立读取
后恢复保存的读取栈、阻塞中的 `setcontext` 及 close/context 转移。bionic 没有公开的
get/set/swapcontext 与 pthread 取消 API；明确报告不可用，不计入 Android 覆盖。

处理器用例对照原生和路由后的真实处理器入口顺序、执行及返回掩码、负载，覆盖公开原子
掩码等待，完整、空、非对称动作掩码，线程及共享队列，合并和已选动作代数。信道启用前
已有注册、出队后同编号新发送、忽略后恢复窗口及嵌套等待分别进行比较。GNU 专用用例
覆盖最后一次屏蔽阶段取消检查前后的取消、阻塞取消，以及保留独立栈上的等待上下文
放弃和恢复；测试不链接跳转拦截器。

独立故障注入覆盖查询、首次写入失败，部分普通动作及辅助动作恢复的回滚，成功回滚后
重试，以及失败回滚必须保留路由且不能进入回收门。启用时扩大已有故障路由掩码的
查询、写入和回滚失败也有覆盖。GNU 还拒绝 stdio 恢复中的可写
mprotect，检查回调回滚；bionic 已核实的原生 stdio 路径不需要修改表。

其他维护用例覆盖故障恢复、元数据布局、描述符导入与私有表、动作代数、一次性动作、
原生掩码、待决丢弃、消费取消与线程退出。内核、策略限制明确报告不可用。安装后的
JNI 验证还检查真实 Guest 调用、模块关闭、运行时停止与 JVM 销毁。另一个安装后 JNI
进程在一次成功调用后注入终止性路由损坏，再检查后续调用、映像关闭和运行时关闭均
拒绝继续执行并保留资源；测试所有者负责丢弃这个刻意保留资源的进程。Android 使用选定
JRE17 的 shell 进程，不据此宣称 APK 沙盒或 ART 兼容。

原生 Host 处理器选择覆盖显式配置的启动适配契约。可选的
[在线信号注册回收](DOMAINS.md#reclaiming-host-registrations) 对接收线程的回执
也使用同一内部等待恢复路径。

上游实现：[Linux 信号选择](https://github.com/torvalds/linux/blob/v6.12/kernel/signal.c)、
[原生 signalfd 复制](https://github.com/torvalds/linux/blob/v6.12/fs/signalfd.c)、
[原子 poll 掩码](https://github.com/torvalds/linux/blob/v6.12/fs/select.c)。

## 消费逻辑 Guest 信号

所属 GNU libc 通过 `__gw_domain_signal_consume_hook` 提供可选的 version 1
消费等待钩子。安装后的使用方以 Guest libc 编译 `signal-consuming.c` 和
`signal-user-copy.c`，绑定有效逻辑接收者，并在准入前启用等待通知。

`sigpending` 返回该接收者已屏蔽的私有与共享待决位。
`sigwait`、`sigwaitinfo`、`sigtimedwait` 从传入的屏蔽集合中消费，先选择
私有队列，再选择共享队列，各队列内遵循 Linux 顺序。GNU 的公开等待将
`SI_TKILL` 转换为 `SI_USER`。内核复制保留 `EFAULT`，输出地址无效时，
已选择的消息仍被消费；输入或超时无效则在选择前失败。

注册表在同一事务中读取待决消息及 futex 代次。接受发布、关闭接收者、进入实际
处理器都会推进代次。发送落在取样与原生等待之间时也不会丢失唤醒。所属 GNU
libc 执行原生取消点。Guest 处理器可以中断尚未选到消息的等待，其他内核投递
则继续使用同一单调时钟截止时间；同时有匹配消息时优先消费该消息。

`core/tests/guest_async.py` 的 GNU 原生对照检查公开等待入口、指针错误、与
真实内核待决队列隔离、发布唤醒阻塞者、取消及 Guest 可见中断。已安装 JNI worker
和收养载体都可以启用同一钩子。

## Guest signalfd

匹配的 GNU libc 在访问 Guest 创建的信号描述符时，将 `signalfd`、`read` 和
`readv` 路由到逻辑接收者。掩码属于打开文件描述。通过 `dup` 的别名更新掩码后，
阻塞中的读取按新掩码选择，并保留已有的非阻塞状态和 close-on-exec 标志。读取先选
调用线程的私有队列，再选 Guest 共享队列。

适配层通过内核复制完整的 Linux `signalfd_siginfo` 记录，保留排队值、`SI_TKILL`、
`EFAULT` 和部分成功时的字节数。首次 `readv` 探测当前内核，选用逐向量读取或
跨向量分散复制。公开读取使用所属 libc 的取消点，两条读取路径都遵守
`SA_RESTART`。读取按实际投递时选定的处置决定是否重启。另一线程在处理器
运行期间修改注册，已选处置继续有效。唤醒时若没有实际投递，重新检查队列。
就绪等待若被实际执行的处理器打断，返回 `EINTR`，包括设置了 `SA_RESTART`
的处理器。

Guest 的 `fdopen`、`fread` 和 `fclose` 使用 GNU `FILE`，保留原生缓冲、
错误标志和描述符所有权。私有 `__read_nocancel` 从同一个逻辑队列读取，
并使用不可取消的等待。`__close_nocancel` 和 `__close_nocancel_nostatus`
回收同一个打开文件描述，最后一个别名关闭时唤醒就绪等待者。无返回状态的关闭
保留 `errno`。动态链接器在引导时使用自身的原生读取与关闭例程。

`poll`、`ppoll`、`select`、`pselect` 和公开的 `epoll` 等待接口检查调用者的
私有及共享待决队列，不消费其中的消息。掩码匹配时才报告输入就绪。普通描述符继续
使用 Linux 的就绪判定，可和 Guest 描述符一起等待。Epoll 支持水平触发、边沿触发、
单次触发后重新启用、按不同描述符编号注册别名，以及嵌套监听。逻辑队列变更通过
私有通知唤醒等待者。调用方重新检查队列后才报告就绪，内部唤醒沿用原始截止时间和
临时信号掩码。

每个适配器为描述符租约预留 4 个 4 KiB 槽位，归还时清零。并发或嵌套调用占满槽位后，
仍可使用匿名映射。两条路径共用原有的取消与栈展开逻辑。零超时调用跳过截止时间采样。
`readv` 每批最多导入 64 个向量的元数据，全部导入后才取出信号，因此输出记录可以
覆盖调用者的向量数组。

每个 Guest signalfd 保留一个对端，用于观察内核的最终关闭。
描述符较多时，运行时把这些私有对端注册到内部 epoll，通过零超时等待检查挂断，
无需逐个轮询仍存活的对端。回收前会核验监视器身份和对端的 socket cookie。
小表、注册不完整或监视器身份无法确认时使用分批轮询。
运行时通过哈希索引按 cookie 定位条目。删除时至多用末项填补一个空位，
并在持锁期间修正索引。分批轮询从后往前检查，保证移入的末项已经检查过。
索引每个槽位占用 8 字节，扩容时重建。

Epoll 与 Linux 一样，用打开文件描述和描述符编号共同标识监听项。
运行时用打开文件描述锁识别 epoll 别名，在最终关闭后回收监听，即使原编号已经复用。
已经开始的读取和 epoll 等待保留
原有的打开文件描述，直到返回或展开。Poll 和 select 在并发关闭或替换后按当前
编号重新检查。复用的编号不会收到旧信号描述符的就绪事件。

Poll 找到首个可读的 epoll 监听项后即可返回就绪。嵌套边沿触发仍计算最新的就绪版本。
每批最多检查 32 个内部探针，仅在当前扫描中复用未就绪的结果，成功复制事件后才消费
对应探针的事件。多个监听项失效时，运行时一次整理数组，保留原顺序与轮询游标的语义。

调用者可以通过启动期拦截层把描述符交给 Host。同一内核 TID 若已绑定 Guest
接收者，可读取自己的 Guest 定向队列和 Guest 共享队列。只有 Host 身份的线程
可以读取 Guest 共享队列。Host 可更新别名的掩码、读取、等待就绪以及关闭描述符。
已启用的 Host [stdio 后端](STDIO.md)提供原生 `FILE` 支持。关闭运行时前应
关闭或替换最后一个应用侧别名，并结束仍在进行的 I/O。

匹配 GNU libc 的 `syscall(2)` 入口也支持创建 Guest signalfd、更新掩码、
读取、就绪等待、关闭和描述符替换。这些调用保留不可取消的系统调用语义，以及
`ppoll`、`pselect6` 和架构提供的 `select` 的 Linux 剩余超时回写。
内联机器指令直接进入 Linux 内核，只能访问内核队列。Host 通过公开 libc
适配器访问 Guest 描述符。

### 共享 Linux 作业控制

`SIGTSTP`、`SIGTTIN`、`SIGTTOU` 和 `SIGCONT` 走原生作业控制。Host
拥有进程级处置，Guest 注册返回 `EBUSY`。Guest 发送遵循 Linux 的停止和恢复、
`SIGCONT` 清除待决停止信号及孤儿进程组规则。这四个信号使用当前执行域的
物理线程掩码。

一个 Guest 描述符可以同时监听逻辑信号和这四个原生信号。运行时同时检查
逻辑队列和非阻塞内核 signalfd。调用者先从 Guest 定向队列取信号，再取 Guest
共享队列和内核作业控制记录。内核队列内由 Linux 排序。`sigpending` 包含
已屏蔽的原生作业控制信号，消费型等待也可同时选择它们和 Guest 信号。

已安装的 worker 和收养载体回归覆盖混合就绪、独立接收者、嵌套 epoll、并发关闭、
超时、掩码、取消和原生跳转清理。回归也覆盖流的缓冲读取、非阻塞错误、不可取消读取
期间推迟取消请求，以及私有关闭后的等待唤醒。桌面 Linux 与 Android ARM64 的
安装版 SDK 回归还验证了 Host 访问、GNU 系统调用入口、注册变化时的重启行为，
以及由父进程观测的三次内核作业停止。

- [GNU FILE 读取与关闭路径](https://github.com/bminor/glibc/blob/glibc-2.42/libio/fileops.c)
- [Linux signalfd 选择与掩码更新](https://github.com/torvalds/linux/blob/v6.12/fs/signalfd.c)
- [Linux 作业控制和停止、恢复信号的选择](https://github.com/torvalds/linux/blob/v6.12/kernel/signal.c)
- [Linux eventpoll 监听标识与生命周期](https://github.com/torvalds/linux/blob/v6.12/fs/eventpoll.c)
- [Linux 打开文件描述锁](https://github.com/torvalds/linux/blob/v6.12/fs/locks.c)
- [旧版 VFS 向量读取](https://github.com/torvalds/linux/blob/v5.4/fs/read_write.c)
