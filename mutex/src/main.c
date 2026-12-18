#include <zephyr/kernel.h>

#define STACKSIZE 1024
#define PRIORITY 7

/* Shared resource protected by a mutex */
struct shared_data {
	int counter;
	char buffer[50];
};

struct shared_data my_data = {0, ""};

/* Define the mutex */
K_MUTEX_DEFINE(my_mutex);

void thread_a_function(void *p1, void *p2, void *p3)
{
	int local_count;

	/* Each thread attempts 5 times to access the shared resource */
	for (int i = 0; i < 5; i++) {
		/* Try to take the mutex (wait indefinitely if it's locked) */
		k_mutex_lock(&my_mutex, K_FOREVER);

		/* Critical section: only this thread may be here */
		local_count = my_data.counter;
		local_count++;
		my_data.counter = local_count;

		printk("[thread_a] acquired mutex, counter = %d\n", my_data.counter);

		k_msleep(100);  /* simulate work */

		/* Release the mutex */
		k_mutex_unlock(&my_mutex);

		k_msleep(50);  /* wait before trying again */
	}
}

void thread_b_function(void *p1, void *p2, void *p3)
{
	int local_count;

	for (int i = 0; i < 5; i++) {
		k_mutex_lock(&my_mutex, K_FOREVER);

		/* Critical section */
		local_count = my_data.counter;
		local_count += 10;
		my_data.counter = local_count;

		printk("[thread_b] acquired mutex, counter = %d\n", my_data.counter);

		k_msleep(100);

		k_mutex_unlock(&my_mutex);

		k_msleep(50);
	}
}

K_THREAD_DEFINE(thread_a, STACKSIZE,
	thread_a_function, NULL, NULL, NULL,
	PRIORITY, 0, 0);

K_THREAD_DEFINE(thread_b, STACKSIZE,
	thread_b_function, NULL, NULL, NULL,
	PRIORITY, 0, 0);

int main(void)
{
	printk("Zephyr mutex demo\n");
	printk("Two threads competing for a shared resource\n");
	return 0;
}