/* memko_touch.c — 内核触摸注入实现
 *
 * 见 memko_touch.h 的约束说明。核心：所有带时间的行为都在 workqueue worker 里，
 * 回调只 memcpy + queue_work。
 */
/* 不 include rw_driver.h：那个头里有 static rwProcMem_read 的前向声明，
 * 在独立编译单元里会触发 -Wundefined-internal（-Werror）。触摸模块只需要
 * memko_touch.h 的类型与标准内核头，不碰 rw_driver 的内部符号。 */
#include "memko_touch.h"

#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/workqueue.h>
#include <linux/mutex.h>
#include <linux/delay.h>
#include <linux/slab.h>
#include <linux/device.h>
#include <linux/string.h>

/* display 像素 → 设备 ABS_MT raw。比例是 display×100（raw 上限是 display×100-1），
 * 不能用 RAW_MAX/DISPLAY_MAX 做除数：119999/1200 与 260799/2608 的整数除法都
 * 得 99，整屏坐标全按 99% 缩小，右/下边缘偏内约 1%。改成乘 100 再对上限钳位。
 * 入队时已钳过 display 上限，这里的钳位是第二道保险（防算术溢出到屏外）。 */
static uint32_t memko_touch_scale(uint32_t p, uint32_t raw_max) {
	uint32_t v = p * MEMKO_TOUCH_RAW_PER_PX;

	return v > raw_max ? raw_max : v;
}

static uint32_t memko_touch_scale_x(uint32_t px) {
	if (px > MEMKO_TOUCH_DISPLAY_MAX_X) px = MEMKO_TOUCH_DISPLAY_MAX_X;
	return memko_touch_scale(px, MEMKO_TOUCH_RAW_MAX_X);
}

static uint32_t memko_touch_scale_y(uint32_t py) {
	if (py > MEMKO_TOUCH_DISPLAY_MAX_Y) py = MEMKO_TOUCH_DISPLAY_MAX_Y;
	return memko_touch_scale(py, MEMKO_TOUCH_RAW_MAX_Y);
}

/* ── 事件注入：标准多点触控 B 协议 ────────────────────────────────────────
 * 真实 focaltech 触屏用 ABS_MT_SLOT + ABS_MT_TRACKING_ID 上报（见
 * getevent -pl 的 ABS_MT_SLOT / TRACKING_ID 项），注入序列必须同构：
 * 只发 BTN_TOUCH + POSITION 的旧 A 协议事件，InputReader 会当成单点设备，
 * 多点手势与真实触摸的事件流也对不上。 */

static void memko_touch_down(struct memko_touch_state *st, struct input_dev *d,
			     uint32_t x, uint32_t y) {
	uint32_t tid = (st->tracking_id + 1) & 0x7fff;

	if (!tid) tid = 1;          /* TRACKING_ID = -1 表示抬起，正数从 1 起 */
	st->tracking_id = tid;

	input_event(d, EV_ABS, ABS_MT_SLOT, MEMKO_TOUCH_INJECT_SLOT);
	input_event(d, EV_ABS, ABS_MT_TRACKING_ID, (int)tid);
	input_event(d, EV_ABS, ABS_MT_POSITION_X, (int)x);
	input_event(d, EV_ABS, ABS_MT_POSITION_Y, (int)y);
	input_event(d, EV_ABS, ABS_MT_TOUCH_MAJOR, MEMKO_TOUCH_PRESSURE);
	input_event(d, EV_ABS, ABS_MT_TOUCH_MINOR, MEMKO_TOUCH_PRESSURE);
	input_event(d, EV_KEY, BTN_TOUCH, 1);
	input_event(d, EV_SYN, SYN_REPORT, 0);
}

static void memko_touch_move(struct input_dev *d, uint32_t x, uint32_t y) {
	input_event(d, EV_ABS, ABS_MT_SLOT, MEMKO_TOUCH_INJECT_SLOT);
	input_event(d, EV_ABS, ABS_MT_POSITION_X, (int)x);
	input_event(d, EV_ABS, ABS_MT_POSITION_Y, (int)y);
	input_event(d, EV_SYN, SYN_REPORT, 0);
}

/* 抬起时同步终点坐标：部分上层按最后一个 POSITION 定位 UP 点。 */
static void memko_touch_up_at(struct input_dev *d, uint32_t x, uint32_t y) {
	input_event(d, EV_ABS, ABS_MT_SLOT, MEMKO_TOUCH_INJECT_SLOT);
	input_event(d, EV_ABS, ABS_MT_POSITION_X, (int)x);
	input_event(d, EV_ABS, ABS_MT_POSITION_Y, (int)y);
	input_event(d, EV_ABS, ABS_MT_TRACKING_ID, -1);
	input_event(d, EV_KEY, BTN_TOUCH, 0);
	input_event(d, EV_SYN, SYN_REPORT, 0);
}

static void memko_touch_worker(struct work_struct *w) {
	struct memko_touch_work *tw = container_of(w, struct memko_touch_work, work);
	struct memko_touch_state *st = container_of(tw, struct memko_touch_state, work);
	struct input_dev *idev;
	uint32_t x, y, x2, y2, hold;

	/* worker 是单线程 workqueue 且一次只排一个 work，这里拿 mutex 是防
	 * 未来改成多线程队列时并发；不持锁调用 msleep 之外的内核 API。 */
	mutex_lock(&st->lock);

	/* 主路径用真实触屏；没有真实触屏时用降级注册的虚拟设备。 */
	idev = st->target ? st->target : st->idev;
	if (!idev) {
		mutex_unlock(&st->lock);
		return;
	}

	x  = memko_touch_scale_x(tw->x);
	y  = memko_touch_scale_y(tw->y);
	x2 = memko_touch_scale_x(tw->x2);
	y2 = memko_touch_scale_y(tw->y2);
	hold = tw->hold_ms;

	memko_touch_down(st, idev, x, y);

	if (!tw->is_swipe) {
		/* tap：按住 hold_ms 后抬起。msleep 在 workqueue 上下文合法。 */
		if (hold) msleep(hold);
		memko_touch_up_at(idev, x, y);
	} else {
		/* swipe：按 ms 分段插值，每段坐标上报 + sync。
		 * 段数钳到 64，步长向上取整到 >=1ms，避免 ms=0 时死循环。 */
		uint32_t steps = hold / MEMKO_TOUCH_SWIPE_STEP_MS;
		uint32_t i;
		if (steps == 0) steps = 1;
		if (steps > MEMKO_TOUCH_SWIPE_MAX_STEPS) steps = MEMKO_TOUCH_SWIPE_MAX_STEPS;
		for (i = 1; i <= steps; i++) {
			uint32_t cx = x + ((x2 - x) * i) / steps;
			uint32_t cy = y + ((y2 - y) * i) / steps;
			msleep(MEMKO_TOUCH_SWIPE_STEP_MS);
			memko_touch_move(idev, cx, cy);
		}
		memko_touch_up_at(idev, x2, y2);
	}
	mutex_unlock(&st->lock);
}

/* ── 真实触屏定位 ────────────────────────────────────────────────────────
 * 走 input class 遍历（input_class 由内核 EXPORT_SYMBOL_GPL 导出），比
 * kallsyms 解析 input_dev_list 稳：class_find_device 自带锁与引用计数，
 * 返回的 device 在 put_device 之前不会被释放，热插拔也不会 UAF。
 * 注意 class device 的 dev_name 是 "input7" 这类编号，真实触屏名在
 * input_dev->name，所以匹配要 container_of 回 input_dev。 */
static int memko_touch_match(struct device *dev, const void *data) {
	struct input_dev *idev = to_input_dev(dev);
	const char *name;

	/* ★容器转换前先验指针：class 的 device 链表不保证每个元素都是 input_dev。
	 * 实测（机型 26048RP6AC / 6.12.69-android16-6）：遍历中一旦混入非 input
	 * 设备，container_of 回来后 idev->name 读到 0x10，strcmp 立刻 level-1
	 * translation fault，insmod 阶段整机 panic。内核虚拟地址最高 16 位恒为
	 * 0xffff，不像就直接当"不匹配"跳过，让 class_find_device 继续遍历，
	 * 最终返回 NULL 落到虚拟设备降级 —— 匹配成功的那一支行为不变。 */
	if (!dev || ((unsigned long)dev >> 48) != 0xffffUL) return 0;
	name = idev->name;
	if (!name || ((unsigned long)name >> 48) != 0xffffUL) return 0;

	return !strcmp(name, (const char *)data);
}

static struct input_dev *memko_touch_find_target(const struct class *cls,
						 struct device **out_dev) {
	struct device *d;

	if (!cls) return NULL;
	d = class_find_device(cls, NULL, MEMKO_TOUCH_TARGET_NAME,
			      memko_touch_match);
	if (!d) return NULL;
	*out_dev = d;
	return to_input_dev(d);
}

/* ── 降级路径：注册虚拟设备（参数对齐真实 focaltech_ts）──────────────── */
static int memko_touch_virtual_init(struct memko_touch_state *st) {
	struct input_dev *idev;
	int err;

	idev = input_allocate_device();
	if (!idev) return -ENOMEM;

	idev->name = MEMKO_TOUCH_TARGET_NAME;
	idev->phys = NULL;              /* 真实触屏的 P: Phys= 为空 */
	idev->id.bustype = BUS_SPI;     /* 真实触屏挂在 SPI 上（Bus=001c） */
	idev->id.vendor = 0;            /* 真实值全 0，不再带 GG 标识 */
	idev->id.product = 0;
	idev->id.version = 0;

	__set_bit(INPUT_PROP_DIRECT, idev->propbit);  /* 真实 PROP=2 */
	__set_bit(EV_KEY, idev->evbit);
	__set_bit(EV_ABS, idev->evbit);
	__set_bit(BTN_TOUCH, idev->keybit);
	__set_bit(BTN_TOOL_FINGER, idev->keybit);

	input_set_abs_params(idev, ABS_MT_POSITION_X, 0, MEMKO_TOUCH_RAW_MAX_X, 0, 0);
	input_set_abs_params(idev, ABS_MT_POSITION_Y, 0, MEMKO_TOUCH_RAW_MAX_Y, 0, 0);
	input_set_abs_params(idev, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);
	input_set_abs_params(idev, ABS_MT_TOUCH_MINOR, 0, 255, 0, 0);
	input_set_abs_params(idev, ABS_MT_WIDTH_MAJOR, 0, 119998, 0, 0);
	input_set_abs_params(idev, ABS_MT_WIDTH_MINOR, 0, 119998, 0, 0);

	/* 槽数对齐真实设备（ABS_MT_SLOT max 9），同时注册 SLOT/TRACKING_ID。 */
	err = input_mt_init_slots(idev, MEMKO_TOUCH_SLOT_COUNT, 0);
	if (err) {
		input_free_device(idev);
		return err;
	}

	err = input_register_device(idev);
	if (err) {
		input_free_device(idev);
		return err;
	}
	st->idev = idev;
	return 0;
}

int memko_touch_init(struct memko_touch_state *st, const struct class *input_class) {
	int err;

	memset(st, 0, sizeof(*st));
	mutex_init(&st->lock);

	/* 优先复用真实触屏：不注册设备 = 不新增 /dev 节点、不新增
	 * /proc/bus/input/devices 条目、不产生 input 注册的 dmesg 行。 */
	st->target = memko_touch_find_target(input_class, &st->target_dev);
	if (!st->target) {
		err = memko_touch_virtual_init(st);
		if (err) return err;
	}

	/* workqueue 名用触屏驱动的常见风格，不用项目前缀（调试面也不留特征）。 */
	st->wq = create_singlethread_workqueue("ft_ts_wq");
	if (!st->wq) {
		if (st->idev) {
			input_unregister_device(st->idev);
			st->idev = NULL;
		}
		if (st->target_dev) {
			put_device(st->target_dev);
			st->target_dev = NULL;
			st->target = NULL;
		}
		return -ENOMEM;
	}
	INIT_WORK(&st->work.work, memko_touch_worker);
	return 0;
}

void memko_touch_exit(struct memko_touch_state *st) {
	if (!st) return;
	if (st->wq) {
		/* 等当前 work 做完（最多 swipe 64×16ms≈1s），再销毁。 */
		flush_workqueue(st->wq);
		destroy_workqueue(st->wq);
		st->wq = NULL;
	}
	if (st->idev) {
		input_unregister_device(st->idev);
		st->idev = NULL;
	}
	if (st->target_dev) {
		put_device(st->target_dev);   /* class_find_device 的引用 */
		st->target_dev = NULL;
	}
	st->target = NULL;
}

/* 入队：只在回调里调用，不 sleep、不拿 mutex。 */
static int memko_touch_queue(struct memko_touch_state *st) {
	if (!st->wq || !(st->target || st->idev)) return -ENODEV;
	/* 新请求覆盖未执行的旧请求：单次触摸场景不需要排队多个。
	 * 若 work 正在跑，queue_work 返回 false，本次参数会覆盖 worker 正在用的
	 * tw 字段——这是有意的"最新请求优先"，但要接受正在执行的那次可能完成后
	 * 才反映新坐标。对靶场单点是可接受的。 */
	queue_work(st->wq, &st->work.work);
	return 0;
}

int memko_touch_queue_tap(struct memko_touch_state *st, uint32_t x, uint32_t y,
                       uint32_t hold_ms) {
	if (x > MEMKO_TOUCH_DISPLAY_MAX_X || y > MEMKO_TOUCH_DISPLAY_MAX_Y)
		return -EINVAL;
	if (hold_ms > 10000) hold_ms = 10000;
	st->work.x = x;
	st->work.y = y;
	st->work.x2 = x;
	st->work.y2 = y;
	st->work.hold_ms = hold_ms;
	st->work.is_swipe = false;
	return memko_touch_queue(st);
}

int memko_touch_queue_swipe(struct memko_touch_state *st, uint32_t x1, uint32_t y1,
                         uint32_t x2, uint32_t y2, uint32_t ms) {
	if (x1 > MEMKO_TOUCH_DISPLAY_MAX_X || y1 > MEMKO_TOUCH_DISPLAY_MAX_Y ||
	    x2 > MEMKO_TOUCH_DISPLAY_MAX_X || y2 > MEMKO_TOUCH_DISPLAY_MAX_Y)
		return -EINVAL;
	if (ms > 10000) ms = 10000;
	st->work.x = x1;
	st->work.y = y1;
	st->work.x2 = x2;
	st->work.y2 = y2;
	st->work.hold_ms = ms;
	st->work.is_swipe = true;
	return memko_touch_queue(st);
}
