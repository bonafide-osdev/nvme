//              ---- nvme.h ----
// this source code (making up part of the nvme driver)
// is copyright 2008 ScottNZ LTD, ALL RIGHTS RESERVED
// this code is covered by the BGL (BFOS Global License)

#ifndef nvme_h
#define nvme_h

#include <pthread.h>
#include "sys/types.h"
#include "sys/cap.h"
#include "vfs/disk.h"

#include "registers.h"

// (times are in 100ths of a second)
#define SECOND 100

#define PAGE 4096
#define SLOTS 8 // how many commands there can be at once, for all of its disks
#define ALL_SLOTS ((1u << SLOTS) - 1)
#define QUEUE_LENGTH 64 // (a page of commands)
#define MAX_DISKS 16 // for each controller
#define TRIES 3

// The memory that a controller can use too
struct shared {
	struct queue_memory {
		struct command commands[QUEUE_LENGTH];
		struct answer answers[QUEUE_LENGTH] __attribute__((aligned(PAGE)));
	} queues[2];
	u8 identity[PAGE] __attribute__((aligned(PAGE)));
	u64 lists[SLOTS][2]; // where the rest of each buffer's pages are
	// (the answer to a read is sent from where the disk's data goes)
	union buffer {
		vfs_disk_read_reply reply;
		u8 bytes[sizeof(vfs_disk_read_reply) + VFS_DISK_READ_MAX];
	} __attribute__((aligned(PAGE))) buffers[SLOTS];
};
_Static_assert(sizeof(vfs_disk_read_reply) % 4 == 0, "a page's data starts at a multiple of 4");
_Static_assert(sizeof(union buffer) == 3 * PAGE, "lists has the last two");

struct queue {
	struct queue_memory *memory;
	u32 physical;
	u32 number;
	u32 next_command, next_answer;
	u8 phase; // what new answers have
};

struct request {
	enum { request_read, request_write, request_flush } type;
	cap_id from; // who wants to know (0: nobody)
	u32 uid; // (what they called it)
	struct disk *disk;
	u64 block;
	u32 count;
	u32 length; // in bytes
	int tries;
	u64 ends; // when it's had long enough
};

// It calls one a namespace. Most only have one
struct disk {
	struct controller *controller;
	u32 id; // VFS's messages have this for it: the same each time that we're started
	u32 namespace;
	u64 blocks;
	u32 block_size;
	bool writable;
	bool told_vfs;
	bool changed; // has anything been written since it was last flushed ?
	u32 flushes; // how many it's doing
	bool sync_failed; // (and nobody's been told)
	u64 next_flush;
};

struct controller {
	struct controller *next;
	u32 device; // devmgr's id for it
	u32 number; // and ours
	// What devmgr says
	u32 base, size;
	bool is_high; // (its registers are above 4 GB)
	u8 irq; // (0: it hasn't got one, so it has to be asked)

	pthread_mutex_t lock; // (for the rest)
	pthread_cond_t slot_free;
	volatile u8 *registers;
	u32 stride; // from one doorbell to the next
	u32 start_time;
	struct shared *shared;
	u32 physical; // where the controller finds that
	struct queue admin, io;
	bool working; // (it's not, if it hasn't started yet, or once it's been given up on)
	bool has_cache; // do its disks have to be told to keep what's written ?

	struct request slots[SLOTS];
	u32 used; // (a bit for each)

	struct disk disks[MAX_DISKS];
	size_t disk_count;
};

static inline u32 reg_get(const struct controller *c, u32 which){
	return *(volatile u32 *)(c->registers + which);
}

static inline void reg_set(const struct controller *c, u32 which, u32 value){
	*(volatile u32 *)(c->registers + which) = value;
}

u64 now(void);

// ---- controller.c ----
// It gets a thread, that starts it and finds its disks
bool controller_start(struct controller *c);
// Stop it, and start it again. (These are for whoever has the lock) false: it won't
bool controller_reset(struct controller *c);
// Add a command to a queue. (There's always room: it's longer than what can be waiting)
void queue_add(const struct controller *c, struct queue *q, const struct command *command);
// Take the next answer from one, if there is one
bool queue_take(struct queue *q, struct answer *a);
// and say that everything that's been taken has been
void queue_taken(const struct controller *c, const struct queue *q);
// Do something, and wait for it. result can be NULL
bool admin_command(struct controller *c, struct command *command, u32 *result);

// ---- disk.c ----
void disks_find(struct controller *c);
void disk_tidy(struct disk *d); // flush it, if it's time to

// ---- requests.c: for whoever has the lock ----
// Do this (waiting for others to be done first, if there are too many). It's answered later
void request_add(struct controller *c, const struct request *r, const void *data);
void requests_finished(struct controller *c); // see if any are
void requests_check(struct controller *c); // is any taking too long ?
void requests_forget(struct controller *c, cap_id from); // it's gone

// ---- main.c: talking to VFS, and FS drivers ----
void vfs_add_disk(struct disk *d);
void vfs_remove_disk(struct disk *d);
// reply is what to answer from: a read's data is after it. count is 0 if it didn't work
void answer(const struct request *r, u32 count, vfs_disk_read_reply *reply);

#endif
