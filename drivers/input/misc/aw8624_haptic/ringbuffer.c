#include <linux/errno.h>
#include <linux/jiffies.h>
#include "ringbuffer.h"

#define BUFFER_SIZE (1024 * 8 + 1)
#define RB_WRITE_TIMEOUT_MS 200

struct rb {
	char *gbuffer;
	atomic_t wr_index;
	atomic_t rd_index;
	atomic_t eof;
	volatile int32_t aval_size;
	atomic_t buf_condition;
	atomic_t exit;
	wait_queue_head_t wait_q;
};

static struct rb *grb;

static int32_t get_free_size(int32_t tail, int32_t head)
{
	if (head == tail)
		return BUFFER_SIZE - 1;
	else if (head < tail)
		return head + BUFFER_SIZE - 1 - tail;
	else
		return head - tail - 1;
}

int write_rb(const char *data, int32_t size)
{
	int32_t tail;
	int32_t head;
	int32_t part;
	long ret;

	if (!grb || !grb->gbuffer || !data || size <= 0)
		return -EINVAL;
	if (size > BUFFER_SIZE - 1)
		return -EINVAL;

	tail = atomic_read(&grb->wr_index);
	head = atomic_read(&grb->rd_index);
	smp_rmb();
	grb->aval_size = get_free_size(tail, head);

	while ((grb->aval_size < size) && (!atomic_read(&grb->exit))) {
		ret = wait_event_interruptible_timeout(
			grb->wait_q,
			(get_free_size(atomic_read(&grb->wr_index),
				       atomic_read(&grb->rd_index)) >= size) ||
			atomic_read(&grb->exit),
			msecs_to_jiffies(RB_WRITE_TIMEOUT_MS));
		if (ret < 0)
			return (int)ret;
		if (ret == 0)
			return -EAGAIN;

		tail = atomic_read(&grb->wr_index);
		head = atomic_read(&grb->rd_index);
		smp_rmb();
		grb->aval_size = get_free_size(tail, head);
	}
	if (atomic_read(&grb->exit) == 1)
		return -EPERM;

	part = BUFFER_SIZE - tail;
	if (part < size) {
		memcpy(grb->gbuffer + tail, data, part);
		memcpy(grb->gbuffer, data + part, size - part);
		tail = size - part;
	} else {
		memcpy(grb->gbuffer + tail, data, size);
		tail += size;
		if (tail >= BUFFER_SIZE)
			tail %= BUFFER_SIZE;
	}
	smp_wmb();
	atomic_set(&grb->wr_index, tail);
	grb->aval_size = get_free_size(tail, head);
	return size;
}

int read_rb(char *data, int32_t size)
{
	int32_t tail;
	int32_t head;
	int32_t filled_size;
	int32_t read_bytes;
	int32_t part;

	if (!grb || !grb->gbuffer || !data || size <= 0)
		return 0;

	tail = atomic_read(&grb->wr_index);
	head = atomic_read(&grb->rd_index);
	smp_rmb();
	grb->aval_size = get_free_size(tail, head);
	filled_size = BUFFER_SIZE - 1 - grb->aval_size;

	read_bytes = MIN(size, filled_size);
	part = BUFFER_SIZE - head;
	if (part < read_bytes) {
		memcpy(data, grb->gbuffer + head, part);
		memcpy(data + part, grb->gbuffer, read_bytes - part);
		head = read_bytes - part;
	} else {
		memcpy(data, grb->gbuffer + head, read_bytes);
		head += read_bytes;
		if (head >= BUFFER_SIZE)
			head %= BUFFER_SIZE;
	}
	smp_wmb();
	atomic_set(&grb->rd_index, head);
	grb->aval_size = get_free_size(tail, head);
	atomic_set(&grb->buf_condition, 1);
	wake_up_interruptible(&grb->wait_q);

	return atomic_read(&grb->eof) ? read_bytes : size;
}

int get_rb_free_size(void)
{
	int32_t tail;
	int32_t head;

	if (!grb)
		return 0;
	tail = atomic_read(&grb->wr_index);
	head = atomic_read(&grb->rd_index);
	grb->aval_size = get_free_size(tail, head);
	return grb->aval_size;
}

int get_rb_avalible_size(void)
{
	if (!grb)
		return 0;
	return BUFFER_SIZE - 1 - get_rb_free_size();
}

int get_rb_max_size(void)
{
	return BUFFER_SIZE - 1;
}

void rb_force_exit(void)
{
	if (!grb)
		return;
	atomic_set(&grb->exit, 1);
	atomic_set(&grb->buf_condition, 1);
	wake_up_interruptible(&grb->wait_q);
}

void rb_end(void)
{
	if (!grb)
		return;
	atomic_set(&grb->eof, 1);
	wake_up_interruptible(&grb->wait_q);
}

int rb_shoule_exit(void)
{
	if (!grb)
		return 1;
	return atomic_read(&grb->eof) || atomic_read(&grb->exit);
}

int create_rb(void)
{
	int32_t tail;
	int32_t head;

	grb = kzalloc(sizeof(struct rb), GFP_KERNEL);
	if (!grb)
		return -ENOMEM;

	grb->gbuffer = kzalloc(BUFFER_SIZE, GFP_KERNEL);
	if (!grb->gbuffer) {
		kfree(grb);
		grb = NULL;
		return -ENOMEM;
	}

	rb_init();
	init_waitqueue_head(&grb->wait_q);
	tail = atomic_read(&grb->wr_index);
	head = atomic_read(&grb->rd_index);
	grb->aval_size = get_free_size(tail, head);
	return 0;
}

void rb_init(void)
{
	if (!grb)
		return;
	atomic_set(&grb->wr_index, 0);
	atomic_set(&grb->rd_index, 0);
	atomic_set(&grb->buf_condition, 0);
	atomic_set(&grb->exit, 0);
	atomic_set(&grb->eof, 0);
	grb->aval_size = BUFFER_SIZE - 1;
}

int release_rb(void)
{
	if (grb) {
		kfree(grb->gbuffer);
		grb->gbuffer = NULL;
		kfree(grb);
		grb = NULL;
	}
	return 0;
}
