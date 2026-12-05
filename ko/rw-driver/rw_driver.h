#ifndef RWPROCMEM_H_
#define RWPROCMEM_H_
#include <linux/module.h>
#include <linux/list.h>
#include <linux/types.h>
#include <linux/fs.h>
#include <linux/errno.h>
#include <linux/mm.h>
#include <linux/sched.h>
#include <linux/init.h>
#include <asm/io.h>
#include <asm/uaccess.h>
#include <linux/uaccess.h>
#include <linux/kernel.h>
#include <linux/version.h>

#include "api_proxy.h"
#include "phy_mem.h"
#include "proc_maps.h"
#include "proc_list.h"
#include "proc_rss.h"
#include "proc_cmdline.h"
#include "ver_control.h"
#ifdef CONFIG_USE_PROC_FILE_NODE
#include <linux/proc_fs.h>
#include "hide_procfs_dir.h"
#include "hide_debugfs_kprobes.h"
#endif

/* ── 【AFEI 移植】三个新组件 ────────────────────────────────────────────────
 * 引入顺序有依赖：rw_symbol_lookup 被 cfi_bypass 依赖。
 * phy_mem_fast 依赖 phy_mem（用其 check_phys_addr_valid_range /
 * size_inside_page），故必须在 phy_mem.h 之后。
 * ────────────────────────────────────────────────────────────────────────*/
#include "rw_symbol_lookup.h"
#include "cfi_bypass.h"
#include "anon_channel.h"
#include "phy_mem_fast.h"
//////////////////////////////////////////////////////////////////

/* 命令号是非连续质数序列，不是 1..N 序号。两处约束：
 *   1) hdr->cmd 是 char，值必须落在 1..127；
 *   2) 已下线功能（原 SET_ROOT=10）与未实现功能（原 GGTOUCH=15/16）的号位
 *      永久释放，不复用、不留占位 case —— 防止用户态误发时命中别的命令。
 * 内核态与 agentd/driver.h 的 MC_* 枚举必须逐项一致。 */
enum {
	MC_INIT_DEVICE_INFO   = 3,
	MC_OPEN_PROCESS       = 5,
	MC_READ_PROCESS_MEMORY  = 7,
	MC_WRITE_PROCESS_MEMORY = 11,
	MC_CLOSE_PROCESS      = 13,
	MC_MAPS_COUNT         = 17,
	MC_MAPS_LIST          = 19,
	MC_ADDR_PHY           = 23,
	MC_PID_LIST           = 29,
	MC_RSS                = 31,
	MC_CMDLINE_ADDR       = 37,
	MC_HIDE_MODULE        = 41,
	MC_ANON_GET_FD        = 43,
	MC_UNHIDE_MODULE      = 47,
	/* MEMKO-TOUCH：内核虚拟触摸（质数序列往后接，避开所有已用号）。
	 * 参数 TAP: p1=x p2=y p3=hold_ms；SWIPE: p1/p2/p3 不用，4 个坐标经 buf 传。 */
	MC_TOUCH_TAP          = 53,
	MC_TOUCH_SWIPE        = 59,
};

//////////////////////////////////////////////////////////////////
//rwProcMemDev设备结构体
struct rwProcMemDev {
#ifdef CONFIG_USE_PROC_FILE_NODE
	struct proc_dir_entry *proc_parent;
	struct proc_dir_entry *proc_entry;
#endif
	bool is_hidden_module; //是否已经隐藏过驱动列表了
};
static struct rwProcMemDev *g_rwProcMem_devp;

static ssize_t rwProcMem_read(struct file* filp, char __user* buf, size_t size, loff_t* ppos);
static const struct proc_ops rwProcMem_proc_ops = {
    .proc_read    = rwProcMem_read,
};

#endif /* RWPROCMEM_H_ */