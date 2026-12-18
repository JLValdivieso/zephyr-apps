// Copyright 2026 CEIMM UPM
// SPDX-License-Identifier: Apache-2.0 WITH SHL-2.1
// Jonathan Lopez-Valdivieso (jonathan.lvaldivieso@upm.es)
//
// Zephyr side demo: four independent periodic tasks (CONTROL, FILTER,
// SECURITY, SENSOR), each with its own priority, period and deadline, call
// into the EROS kernel catalog (main.c) with the FT mode that matches
// their criticality. 

// Requires main.c (EROS program) already running on the island,

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <stdint.h>
#include <stdbool.h>

/* ---------------------------------------------------------------------- */
/* EROS register map (must match main.c running on the island)           */
/* ---------------------------------------------------------------------- */

#define REG32(a) (*(volatile uint32_t *)(a))
/*
 * EROS memory map (sw/linker/link.ld.tpl):
 *   0x0306_0000 - 0x0306_FFFF  RAM bank 0: code (entry 0x0306_0180)
 *   0x0307_0000 - 0x0307_FFBF  RAM bank 1: data, heap and stack from the bottom
 *   0x0307_C000                mailbox (applications/cheshire-gc, MBX)
 *   0x0307_C100                fault injection words (cheshire-gc)
 *   0x0307_C200 - 0x0307_C3FF  input vectors, one 0x80-byte slot per task
 *   0x0307_E000                safe copy (checkpoint: registers + stack)
 *   0x0308_0000                EROS CSRs (Safe_wrapper_ctrl_regs.h)
 */
#define EROS_BASE      0x03080000
#define EROS_ENTRY     0x03060180
#define EROS_SAFE_COPY 0x0307E000
#define EROS_MBX_BASE  0x0307C000

#define SAFE_CONFIGURATION     REG32(EROS_BASE + 0x00)
#define DMR_MASK               REG32(EROS_BASE + 0x04)
#define MASTER_CORE            REG32(EROS_BASE + 0x08)
#define START                  REG32(EROS_BASE + 0x10)
#define END_SW_ROUTINE         REG32(EROS_BASE + 0x1C)
#define ENTRY_ADDRESS          REG32(EROS_BASE + 0x20)
#define SAFE_COPY_ADDRESS      REG32(EROS_BASE + 0x24)
#define INTERRUPT_CONTROLLER   REG32(EROS_BASE + 0x28)
#define DMR_REC                REG32(EROS_BASE + 0x30)
#define PREEMPTIVE_CTRL_STATUS REG32(EROS_BASE + 0x3C)

#define MBX(n)      REG32(EROS_MBX_BASE + ((n) * 4)) /* Mailbox registers */
#define MBXi(n)     (*(volatile int32_t *)(EROS_MBX_BASE + ((n) * 4)))
#define EROS_INJ(n) REG32(EROS_MBX_BASE + 0x100 + ((n) * 4)) /* Fault injection registers */

/* One 0x80-byte slot per task, following the spacing already used by
 * VEC_SENSOR/VEC_SECURITY/VEC_CONTROL in zephyr_tasks.c. */
#define VEC_SENSOR   0x0307C200
#define VEC_SECURITY 0x0307C280
#define VEC_CONTROL  0x0307C300
#define VEC_FILTER   0x0307C380

#define MBX_IDLE 0x00000000u
#define MBX_DONE 0x0D09E000u
#define V_OK     0x0000A00Du

// Kernel IDs
#define K_DOTPROD 1
#define K_FIR     2
#define K_PID     3
#define K_CRC     4

#define SINGLE_MODE   0x0
#define TCLS_MODE     0x1
#define DCLS_MODE     0x2
#define LOCKSTEP_MODE 0x3

#define EROS_POLL_TIMEOUT 10000000u

#define EXPECTED_CONTROL_OUT0  412          /* K_PID  u   */
#define EXPECTED_CONTROL_OUT1  37           /* K_PID  integ */
#define EXPECTED_FILTER_OUT0   49           /* K_FIR  acc */
#define EXPECTED_SECURITY_OUT0 0x05E0F729   /* K_CRC crc  */
#define EXPECTED_SENSOR_OUT0   142          /* K_DOTPROD acc */

#define CONTROL_PRIO         3
#define CONTROL_PERIOD_MS    20
#define CONTROL_DEADLINE_US  15000

#define FILTER_PRIO          4
#define FILTER_PERIOD_MS     40
#define FILTER_DEADLINE_US   32000

#define SECURITY_PRIO        5
#define SECURITY_PERIOD_MS   50
#define SECURITY_DEADLINE_US 40000

#define SENSOR_PRIO          5
#define SENSOR_PERIOD_MS     100
#define SENSOR_DEADLINE_US   80000

#define REPORTER_PRIO 8
#define STACK_SIZE    2048

/* ---------------------------------------------------------------------- */
/* Shared resources                                                       */
/* ---------------------------------------------------------------------- */

K_MUTEX_DEFINE(eros_mutex);

typedef struct {
	const char *name;
	int         id;
	uint32_t    job;
	uint32_t    response_us;
	uint32_t    deadline_us;
	uint32_t    lock_wait_us;  /* time spent waiting to acquire eros_mutex */
	uint32_t    load_cycles;   /* raw cycles: load_at() copying the input buffer */
	uint32_t    exec_cycles;   /* raw cycles: eros_launch() -> MBX_DONE / timeout */
	bool        missed;
	bool        recovered;
	int32_t     verdict;
	int32_t     out0, out1;
	int32_t     expected_out0;
	int         has_out1;
	int32_t     expected_out1;
} report_t;

/* FIFO between the real-time tasks and the reporter thread. Tasks push and
 * move on immediately; printk never eats into their time budget. */
K_MSGQ_DEFINE(report_q, sizeof(report_t), 16, __alignof__(report_t));

enum {
	ID_CONTROL  = 0,
	ID_FILTER   = 1,
	ID_SECURITY = 2,
	ID_SENSOR   = 3,
	NUM_TASKS   = 4
};

/* ---------------------------------------------------------------------- */
/* EROS helpers                                                           */
/* ---------------------------------------------------------------------- */

static void load_at(uint32_t addr, const int32_t *src, int n)
{
	volatile int32_t *v = (volatile int32_t *)addr;

	for (int i = 0; i < n; i++) {
		v[i] = src[i];
	}
	__asm__ volatile ("fence" ::: "memory");
}

static void eros_launch(void)
{
	START = 0;
	SAFE_CONFIGURATION = 0;
	/* Must be 0: the EROS FSM does not start while a preemption is pending */
	PREEMPTIVE_CTRL_STATUS = 0;
	END_SW_ROUTINE = 0;
	DMR_MASK = 0x5;
	MASTER_CORE = 0x1;
	SAFE_COPY_ADDRESS = EROS_SAFE_COPY;
	ENTRY_ADDRESS = EROS_ENTRY;
	INTERRUPT_CONTROLLER = 0;
	START = 1;
}

static void eros_call(const char *name, int id, uint32_t job,
		       uint32_t release_cyc, uint32_t deadline_us,
		       int32_t kernel_id, int32_t ft_mode, uint32_t addr,
		       const int32_t *data, int n, int data_len,
		       int32_t expected_out0, int has_out1, int32_t expected_out1,
		       int32_t *out0, int32_t *out1)
{
	
	uint32_t t_load0 = k_cycle_get_32();
	load_at(addr, data, data_len);
	uint32_t t_load1 = k_cycle_get_32();

	uint32_t pre_lock = k_cycle_get_32();
	k_mutex_lock(&eros_mutex, K_FOREVER);
	uint32_t got_lock = k_cycle_get_32();

	MBX(1) = kernel_id;
	MBX(2) = ft_mode;
	MBX(3) = n;
	MBX(4) = addr;
	__asm__ volatile ("fence" ::: "memory");
	EROS_INJ(0) = 1;  // trigger armed
	EROS_INJ(1) = 0;
	__asm__ volatile ("fence" ::: "memory");

	uint32_t t_launch = k_cycle_get_32();
	eros_launch();

	uint32_t rec = 0, g = 0;

	while (g++ < EROS_POLL_TIMEOUT) {
		uint32_t dmr = DMR_REC;
		if (dmr != 0) {
			rec = dmr;
		}
		if (MBX(0) == MBX_DONE) {
			break;
		}
	}
	uint32_t t_done = k_cycle_get_32();

	*out0 = MBXi(6);
	*out1 = MBXi(7);
	int32_t verdict = MBXi(8);
	MBX(0) = MBX_IDLE;

	k_mutex_unlock(&eros_mutex);
	uint32_t finish = k_cycle_get_32();

	report_t rep = {
		.name = name,
		.id = id,
		.job = job,
		.response_us = k_cyc_to_us_floor32(finish - release_cyc),
		.deadline_us = deadline_us,
		.lock_wait_us = k_cyc_to_us_floor32(got_lock - pre_lock),
		.load_cycles = t_load1 - t_load0,
		.exec_cycles = t_done - t_launch,
		.recovered = (rec != 0),
		.verdict = verdict,
		.out0 = *out0,
		.out1 = *out1,
		.expected_out0 = expected_out0,
		.has_out1 = has_out1,
		.expected_out1 = expected_out1,
	};
	rep.missed = rep.response_us > rep.deadline_us;

	k_msgq_put(&report_q, &rep, K_NO_WAIT);
}

/* ---------------------------------------------------------------------- */
/* CONTROL task -- highest priority, tightest deadline, K_PID / TCLS_MODE */
/* ---------------------------------------------------------------------- */

K_SEM_DEFINE(control_release, 0, 1);
static volatile uint32_t control_release_cyc;

void control_timer_cb(struct k_timer *t)
{
	ARG_UNUSED(t);
	control_release_cyc = k_cycle_get_32();
	k_sem_give(&control_release);
}
K_TIMER_DEFINE(control_timer, control_timer_cb, NULL);

static void control_task(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1); ARG_UNUSED(p2); ARG_UNUSED(p3);
	uint32_t job = 0;
	int32_t integ = 0;

	k_timer_start(&control_timer, K_MSEC(CONTROL_PERIOD_MS),
		      K_MSEC(CONTROL_PERIOD_MS));

	while (1) {
		k_sem_take(&control_release, K_FOREVER);
		uint32_t release = control_release_cyc;

		job++;
		/* Kp, Ki, Kd, setpoint, measured, integral, err_prev -- k_pid
		 * uses exactly these 7 words, so n == data_len here. */
		int32_t data[7] = { 256, 32, 64, 1000, 700, integ, 0 };
		int32_t out0, out1;

		eros_call("CONTROL", ID_CONTROL, job, release, CONTROL_DEADLINE_US,
			  K_PID, TCLS_MODE, VEC_CONTROL, data, 7, 7,
			  EXPECTED_CONTROL_OUT0, 1, EXPECTED_CONTROL_OUT1, &out0, &out1);

		integ = 0; // for demo we will not use out1 as a return value; /* PID keeps its integral term across jobs */
	}
}

/* ---------------------------------------------------------------------- */
/* FILTER task -- signal conditioning, K_FIR / LOCKSTEP_MODE              */
/* ---------------------------------------------------------------------- */

K_SEM_DEFINE(filter_release, 0, 1);
static volatile uint32_t filter_release_cyc;

void filter_timer_cb(struct k_timer *t)
{
	ARG_UNUSED(t);
	filter_release_cyc = k_cycle_get_32();
	k_sem_give(&filter_release);
}
K_TIMER_DEFINE(filter_timer, filter_timer_cb, NULL);

static void filter_task(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1); ARG_UNUSED(p2); ARG_UNUSED(p3);
	uint32_t job = 0;

	k_timer_start(&filter_timer, K_MSEC(FILTER_PERIOD_MS),
		      K_MSEC(FILTER_PERIOD_MS));

	while (1) {
		k_sem_take(&filter_release, K_FOREVER);
		uint32_t release = filter_release_cyc;

		job++;
		/* n=4 taps: first 4 words are the samples x[], next 4 are
		 * the coefficients h[] -- k_fir needs 2*n=8 words total. */
		int32_t data[8] = { 120, 100, 90, 80,   64, 32, 16, 8 };
		int32_t out0, out1;

		eros_call("FILTER", ID_FILTER, job, release, FILTER_DEADLINE_US,
			  K_FIR, LOCKSTEP_MODE, VEC_FILTER, data, 4, 8,
			  EXPECTED_FILTER_OUT0, 0, 0, &out0, &out1);
	}
}

/* ---------------------------------------------------------------------- */
/* SECURITY task -- mid priority, security-critical, K_CRC / DCLS_MODE    */
/* ---------------------------------------------------------------------- */

K_SEM_DEFINE(security_release, 0, 1);
static volatile uint32_t security_release_cyc;

void security_timer_cb(struct k_timer *t)
{
	ARG_UNUSED(t);
	security_release_cyc = k_cycle_get_32();
	k_sem_give(&security_release);
}
K_TIMER_DEFINE(security_timer, security_timer_cb, NULL);

static void security_task(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1); ARG_UNUSED(p2); ARG_UNUSED(p3);
	uint32_t job = 0;

	k_timer_start(&security_timer, K_MSEC(SECURITY_PERIOD_MS),
		      K_MSEC(SECURITY_PERIOD_MS));

	while (1) {
		k_sem_take(&security_release, K_FOREVER);
		uint32_t release = security_release_cyc;

		job++;
		/* k_crc reads exactly n words, so n == data_len here. */
		int32_t data[4] = { 0x11223344, 0x55667788, 0x00, 0xFFFFFFFF };
		int32_t out0, out1;

		eros_call("SECURITY", ID_SECURITY, job, release, SECURITY_DEADLINE_US,
			  K_CRC, DCLS_MODE, VEC_SECURITY, data, 4, 4,
			  EXPECTED_SECURITY_OUT0, 0, 0, &out0, &out1);
	}
}

/* ---------------------------------------------------------------------- */
/* SENSOR task -- lowest priority, non-critical, K_DOTPROD / SINGLE_MODE  */
/* ---------------------------------------------------------------------- */

K_SEM_DEFINE(sensor_release, 0, 1);
static volatile uint32_t sensor_release_cyc;

void sensor_timer_cb(struct k_timer *t)
{
	ARG_UNUSED(t);
	sensor_release_cyc = k_cycle_get_32();
	k_sem_give(&sensor_release);
}
K_TIMER_DEFINE(sensor_timer, sensor_timer_cb, NULL);

static void sensor_task(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1); ARG_UNUSED(p2); ARG_UNUSED(p3);
	uint32_t job = 0;

	k_timer_start(&sensor_timer, K_MSEC(SENSOR_PERIOD_MS),
		      K_MSEC(SENSOR_PERIOD_MS));

	while (1) {
		k_sem_take(&sensor_release, K_FOREVER);
		uint32_t release = sensor_release_cyc;

		job++;
		/* n=4 pairs, interleaved: k_dotprod needs 2*n=8 words total. */
		int32_t data[8] = { 256, 100, 128, 64, 64, 32, 32, 16 };
		int32_t out0, out1;

		eros_call("SENSOR", ID_SENSOR, job, release, SENSOR_DEADLINE_US,
			  K_DOTPROD, SINGLE_MODE, VEC_SENSOR, data, 4, 8,
			  EXPECTED_SENSOR_OUT0, 0, 0, &out0, &out1);
	}
}

/* ---------------------------------------------------------------------- */
/* Reporter thread -- consumes report_q, prints per-job line + running    */
/* deadline-miss statistics per task. Never touches EROS or the mutex, so */
/* its priority does not affect the correctness of the measurements,      */
/* only how quickly they get printed.                                    */
/* ---------------------------------------------------------------------- */

struct task_stats {
	uint32_t jobs;
	uint32_t misses;
	uint32_t worst_us;
};
static struct task_stats stats[NUM_TASKS];

static void reporter_task(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1); ARG_UNUSED(p2); ARG_UNUSED(p3);
	report_t rep;

	while (1) {
		k_msgq_get(&report_q, &rep, K_FOREVER);

		struct task_stats *s = &stats[rep.id];

		s->jobs++;
		if (rep.missed) {
			s->misses++;
		}
		if (rep.response_us > s->worst_us) {
			s->worst_us = rep.response_us;
		}

		bool match0 = (rep.out0 == rep.expected_out0);
		bool match1 = !rep.has_out1 || (rep.out1 == rep.expected_out1);
		bool match = match0 && match1;

		printk("[%-8s] job=%-4u resp=%5u us lock_wait=%5u us "
		       "load_cyc=%6u exec_cyc=%8u deadline=%5u us %-4s verdict=%s%s "
		       "match=%-3s | misses %u/%u worst=%u us\n",
		       rep.name, rep.job, rep.response_us, rep.lock_wait_us,
		       rep.load_cycles, rep.exec_cycles,
		       rep.deadline_us, rep.missed ? "MISS" : "ok",
		       rep.verdict == V_OK ? "OK" : "BAD",
		       rep.recovered ? " (recovered)" : "",
		       match ? "yes" : "NO",
		       s->misses, s->jobs, s->worst_us);
	}
}

/* ---------------------------------------------------------------------- */
/* Threads and entry point                                                */
/* ---------------------------------------------------------------------- */

K_THREAD_DEFINE(control_thread, STACK_SIZE, control_task,
	NULL, NULL, NULL, CONTROL_PRIO, 0, 0);

K_THREAD_DEFINE(filter_thread, STACK_SIZE, filter_task,
	NULL, NULL, NULL, FILTER_PRIO, 0, 0);

K_THREAD_DEFINE(security_thread, STACK_SIZE, security_task,
	NULL, NULL, NULL, SECURITY_PRIO, 0, 0);

K_THREAD_DEFINE(sensor_thread, STACK_SIZE, sensor_task,
	NULL, NULL, NULL, SENSOR_PRIO, 0, 0);

K_THREAD_DEFINE(reporter_thread, STACK_SIZE, reporter_task,
	NULL, NULL, NULL, REPORTER_PRIO, 0, 0);

int main(void)
{
	printk("=====================================\n");
	printk(" Zephyr + EROS real-time demo\n");
	printk(" 4 kernels x 4 FT modes, 1 per RT task\n");
	printk("=====================================\n");
	printk("CONTROL  prio=%d period=%dms deadline=%dus  K_PID     / TCLS_MODE\n",
	       CONTROL_PRIO, CONTROL_PERIOD_MS, CONTROL_DEADLINE_US);
	printk("FILTER   prio=%d period=%dms deadline=%dus  K_FIR     / LOCKSTEP_MODE\n",
	       FILTER_PRIO, FILTER_PERIOD_MS, FILTER_DEADLINE_US);
	printk("SECURITY prio=%d period=%dms deadline=%dus  K_CRC     / DCLS_MODE\n",
	       SECURITY_PRIO, SECURITY_PERIOD_MS, SECURITY_DEADLINE_US);
	printk("SENSOR   prio=%d period=%dms deadline=%dus  K_DOTPROD / SINGLE_MODE\n",
	       SENSOR_PRIO, SENSOR_PERIOD_MS, SENSOR_DEADLINE_US);
	printk("=====================================\n");
	return 0;
}