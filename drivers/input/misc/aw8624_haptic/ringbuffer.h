#ifndef _RINGBUFFER_H_
#define _RINGBUFFER_H_

#include <linux/atomic.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/timer.h>
#include <linux/workqueue.h>

#ifndef MIN
#define MIN(x, y) ((x) < (y) ? (x) : (y))
#endif

int write_rb(const char *data, int32_t size);
int read_rb(char *data, int32_t size);
int get_rb_free_size(void);
int get_rb_max_size(void);
void rb_force_exit(void);
void rb_end(void);
int rb_shoule_exit(void);
int create_rb(void);
void rb_init(void);
int release_rb(void);
int get_rb_avalible_size(void);

#endif
