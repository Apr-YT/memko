obj-m += brk-driver.o
brk-driver-y := brk_driver.o
ccflags-y += -Wno-error
# anti_ptrace_detection.h 里的未用 static 函数会被内核 -Werror 判死；
# 这两个 -Wno-* 是原来 build_ko.sh gen_hwbp_makefile 里生成版带上的，切到
# ko/ 快照做事实源后必须补进来，否则编不过。
ccflags-y += -Wno-missing-prototypes -Wno-unused-function
# 不生成 .debug_* 段。默认构建会把完整 DWARF（源码行表、结构体布局、
# 分支位置）打进 .ko，任何人 readelf --debug-dump 就能零成本读出全部
# 命令码与 ioctl 报文布局。复核方法：
#   readelf -S brk-driver.ko | grep debug_   # 应为空
# 保留符号表（不要 --strip-all），否则 __this_module 段会一起丢。
ccflags-y += -g0
# 同上：把 __FILE__ 写进 .rodata 的构建路径重写掉（只靠 -g0 不够）。
ccflags-y += -ffile-prefix-map=$(src)=/build
