//              ---- requests.c ----
// this source code (making up part of the nvme driver)
// is copyright 2008 ScottNZ LTD, ALL RIGHTS RESERVED
// this code is covered by the BGL (BFOS Global License)

// What its disks have to do. Each request has a slot, and they can finish in any order

#include <stddef.h>
#include "stdio.h"
#include "string.h"

#include "nvme.h"

#define REQUEST_TIME (4 * SECOND) // (FS drivers don't wait for more than 10, and it's tried again)
#define FLUSH_TIME (30 * SECOND)

static u8 *slot_data(const struct controller *c, u32 slot){
	return &c->shared->buffers[slot].bytes[sizeof(vfs_disk_read_reply)];
}

static void issue(struct controller *c, u32 slot){
	static const u8 opcodes[] = { [request_read] = IO_READ, [request_write] = IO_WRITE, [request_flush] = IO_FLUSH };
	struct request *r = &c->slots[slot];
	struct command command = {
		.opcode = opcodes[r->type],
		.id = slot,
		.namespace = r->disk->namespace,
	};
	if(r->type != request_flush){
		const u32 buffer = c->physical + offsetof(struct shared, buffers) + slot * sizeof(union buffer);
		const u32 end = sizeof(vfs_disk_read_reply) + r->length;
		command.data[0] = buffer + sizeof(vfs_disk_read_reply);
		if(end > 2 * PAGE){
			c->shared->lists[slot][0] = buffer + PAGE;
			c->shared->lists[slot][1] = buffer + 2 * PAGE;
			command.data[1] = c->physical + offsetof(struct shared, lists) + slot * sizeof(c->shared->lists[0]);
		}else if(end > PAGE){
			command.data[1] = buffer + PAGE;
		}
		command.words[0] = r->block;
		command.words[1] = r->block >> 32;
		command.words[2] = r->count - 1;
	}
	r->tries++;
	r->ends = now() + (r->type == request_flush ? FLUSH_TIME : REQUEST_TIME);
	queue_add(c, &c->io, &command);
}

static void finish(struct controller *c, u32 slot, bool ok){
	const struct request r = c->slots[slot];
	struct disk *d = r.disk;
	c->used &= ~(1u << slot);
	if(!ok){
		static const char *const names[] = { [request_read] = "read", [request_write] = "write to", [request_flush] = "flush" };
		printf("NVME: couldn't %s disk 0x%x (at block %u)\n", names[r.type], (unsigned)d->id, (unsigned)r.block);
	}
	if(r.type == request_write){
		d->changed = d->changed || c->has_cache; // (some of it could have been, if it failed)
	}else if(r.type == request_flush){
		d->flushes--;
		d->sync_failed = d->sync_failed || !ok;
		ok = !d->sync_failed;
		if(r.from.id != 0){
			d->sync_failed = false; // (they know now)
		}
	}
	answer(&r, ok ? r.count : 0, &c->shared->buffers[slot].reply);
	pthread_cond_broadcast(&c->slot_free);
}

void requests_finished(struct controller *c){
	struct answer a;
	bool any = false;
	if(!c->working){
		return;
	}
	while(queue_take(&c->io, &a)){
		any = true;
		if(a.id >= SLOTS || !(c->used & (1u << a.id))){
			printf("NVME: controller %u finished something that it wasn't doing (%u)\n", (unsigned)c->number, a.id);
			continue;
		}
		const bool ok = !(a.status & ANSWER_ERROR);
		if(!ok && !(a.status & ANSWER_DONT_RETRY) && c->slots[a.id].tries < TRIES){
			issue(c, a.id);
		}else{
			finish(c, a.id, ok);
		}
	}
	if(any){
		queue_taken(c, &c->io);
	}
}

static void give_up(struct controller *c){
	printf("NVME: controller %u doesn't work any more\n", (unsigned)c->number);
	c->working = false;
	for(u32 i = 0; i < SLOTS; i++){
		if(c->used & (1u << i)){
			finish(c, i, false);
		}
	}
	for(size_t i = 0; i < c->disk_count; i++){
		vfs_remove_disk(&c->disks[i]);
	}
	pthread_cond_broadcast(&c->slot_free);
}

void requests_check(struct controller *c){
	if(!c->working){
		return;
	}
	const u32 status = reg_get(c, REG_STATUS);
	const u64 time = now();
	bool late = false;
	for(u32 i = 0; i < SLOTS; i++){
		late = late || ((c->used & (1u << i)) && time > c->slots[i].ends);
	}
	if(status == 0xFFFFFFFF){
		give_up(c); // (it's been unplugged)
	}else if(late || (status & STATUS_FATAL)){
		printf("NVME: controller %u %s, so it's being reset\n", (unsigned)c->number, late ? "is taking too long" : "has failed");
		if(!controller_reset(c)){
			give_up(c);
			return;
		}
		// (it's forgotten all of them)
		for(u32 i = 0; i < SLOTS; i++){
			if(!(c->used & (1u << i))){
				continue;
			}
			if(c->slots[i].tries < TRIES - 1){
				issue(c, i);
			}else{
				finish(c, i, false);
			}
		}
	}
}

void request_add(struct controller *c, const struct request *r, const void *data){
	while(c->working && c->used == ALL_SLOTS){
		pthread_cond_wait(&c->slot_free, &c->lock);
	}
	if(!c->working){
		vfs_disk_read_reply reply;
		answer(r, 0, &reply);
		return;
	}
	const u32 slot = __builtin_ctz(~c->used);
	c->used |= 1u << slot;
	c->slots[slot] = *r;
	if(r->type == request_write){
		memcpy(slot_data(c, slot), data, r->length);
	}else if(r->type == request_flush){
		r->disk->flushes++;
		r->disk->changed = false;
	}
	issue(c, slot);
}

void requests_forget(struct controller *c, cap_id from){
	for(u32 i = 0; i < SLOTS; i++){
		if((c->used & (1u << i)) && c->slots[i].from.id == from.id){
			c->slots[i].from.id = 0;
		}
	}
}
