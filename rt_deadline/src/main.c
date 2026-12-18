/*
 * Real-time demo: a high-priority periodic task with a deadline shares a bus
 * (guarded by a mutex) with a low-priority task. The low-priority task holds
 * the bus for a long time, so the sensor task sometimes misses its deadline.
 * Response times are measured and deadline misses are counted.
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

#define STACK_SIZE 2048

/* In Zephyr preemptive threads: lower number = higher priority */
#define PRIO_SENSOR 3   /* high priority */
#define PRIO_LOGGER 7   /* low priority  */

/* Timing parameters (milliseconds) */
#define SENSOR_PERIOD_MS   	 75
#define SENSOR_DEADLINE_MS   25
#define SENSOR_WORK_MS       10    /* time inside the critical section */

#define LOGGER_PERIOD_MS    130
#define LOGGER_HOLD_MS       60   /* long critical section: the culprit */

/* Shared resource guarded by the mutex (e.g. a shared bus / peripheral) */
K_MUTEX_DEFINE(bus_mutex);

/* Semaphore used to release the sensor task once per period */
K_SEM_DEFINE(sensor_release, 0, 1);

/* Release timestamp published by the periodic timer ISR (cycles) */
static volatile uint32_t sensor_release_cyc;

/* Statistics */
static uint32_t sensor_jobs;
static uint32_t sensor_misses;

/* Periodic timer: fires every SENSOR_PERIOD_MS and releases the sensor task */
void sensor_timer_cb(struct k_timer *t)
{
	ARG_UNUSED(t);
	/* Timestamp the release instant, then unblock the task */
	sensor_release_cyc = k_cycle_get_32();
	k_sem_give(&sensor_release);
}
K_TIMER_DEFINE(sensor_timer, sensor_timer_cb, NULL);

void sensor_function(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1); ARG_UNUSED(p2); ARG_UNUSED(p3);

	k_timer_start(&sensor_timer, K_MSEC(SENSOR_PERIOD_MS),
		      K_MSEC(SENSOR_PERIOD_MS));

	for (int i = 0; i < 100; i++) {  /* Example: run 10 iterations */
		/* Wait for the periodic release coming from the timer ISR */
		k_sem_take(&sensor_release, K_FOREVER);
		uint32_t release = sensor_release_cyc;

		/* Needs the shared bus -> may block here if logger holds it */
		k_mutex_lock(&bus_mutex, K_FOREVER);
		k_busy_wait(SENSOR_WORK_MS * 1000);   /* actual work */
		k_mutex_unlock(&bus_mutex);

		/* Response time = finish - intended release */
		uint32_t finish = k_cycle_get_32();
		uint32_t resp_us = k_cyc_to_us_floor32(finish - release);

		sensor_jobs++;
		bool missed = resp_us > (SENSOR_DEADLINE_MS * 1000);
		if (missed) {
			sensor_misses++;
		}

		printk("[sensor] job=%u response=%u us deadline=%u us %s "
		       "(misses %u/%u)\n",
		       sensor_jobs, resp_us, SENSOR_DEADLINE_MS * 1000,
		       missed ? "MISS" : "ok", sensor_misses, sensor_jobs);
	}
}

void logger_function(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1); ARG_UNUSED(p2); ARG_UNUSED(p3);

	for (int i = 0; i < 100; i++) { 
		k_mutex_lock(&bus_mutex, K_FOREVER);
		/* Long critical section: holds the bus far beyond the sensor's slack */
		k_busy_wait(LOGGER_HOLD_MS * 1000);
		k_mutex_unlock(&bus_mutex);

		k_sleep(K_MSEC(LOGGER_PERIOD_MS - LOGGER_HOLD_MS));
	}
}

K_THREAD_DEFINE(sensor_thread, STACK_SIZE,
	sensor_function, NULL, NULL, NULL,
	PRIO_SENSOR, 0, 0);

K_THREAD_DEFINE(logger_thread, STACK_SIZE,
	logger_function, NULL, NULL, NULL,
	PRIO_LOGGER, 0, 0);

int main(void)
{
	printk("Zephyr real-time deadline demo\n");
	printk("sensor: prio=%d period=%d ms deadline=%d ms\n",
	       PRIO_SENSOR, SENSOR_PERIOD_MS, SENSOR_DEADLINE_MS);
	printk("logger: prio=%d holds the bus %d ms per period\n",
	       PRIO_LOGGER, LOGGER_HOLD_MS);
	return 0;
}