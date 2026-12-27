//              ---- main.c ----
// this source code (making up part of the nvme driver)
// is copyright 2008 ScottNZ LTD, ALL RIGHTS RESERVED
// this code is covered by the BGL (BFOS Global License)

// NVMe disks: the ones that are on PCI Express themselves, instead of on a SATA controller

#include "stdio.h"
#include "stdlib.h"
#include "sys/os.h"
#include "devmgr/devmgr.h"
#include "vfs/disk.h"

#include "nvme.h"

// Any of the packets that devmgr, VFS or an FS driver sends
union packet {
	devmgr_packet header; // (VFS's is the same)
	devmgr_driver_find_device device;
	devmgr_device_get_info info;
	devmgr_driver_engine_connect engine;
	vfs_disk_read read;
	vfs_disk_write write;
	vfs_disk_sync sync;
	char data[sizeof(vfs_disk_write) + VFS_DISK_READ_MAX];
	vfs_disk_fs_driver fs;
};

#define PCI_BAR1 0x14 // (the top half of where its registers are)

static struct controller *controllers = NULL; // (only this thread changes it)
static cap_id vfs = { 0 }; // (once it has us)

// ---- VFS ----
static bool tell_vfs(const void *what, size_t size){
	if(!ipc_reply(vfs, (void *)what, size, NULL, 0)){
		printf("NVME: couldn't talk to VFS\n");
		return false;
	}
	return true;
}

void vfs_add_disk(struct disk *d){
	const vfs_disk_register vdr = {
		.header = { VFS_DISK_REGISTER, sizeof(vdr) - sizeof(vfs_packet) },
		.localid = d->id,
		.block_size = d->block_size,
		.blocks = d->blocks,
		.readable = true,
		.writable = d->writable,
	};
	if(vfs.id != 0){ // (or it's told once we have it)
		d->told_vfs = tell_vfs(&vdr, sizeof(vdr));
	}
}

void vfs_remove_disk(struct disk *d){
	const vfs_disk_gone vdg = {
		.header = { VFS_DISK_GONE, sizeof(vdg) - sizeof(vfs_packet) },
		.localid = d->id,
	};
	if(d->told_vfs){
		tell_vfs(&vdg, sizeof(vdg));
	}
	d->told_vfs = false;
}

static void engine_connected(cap_id cap){
	__atomic_store_n(&vfs.id, cap.id, __ATOMIC_SEQ_CST); // (a controller that's just found its disks looks at it)
	for(struct controller *c = controllers; c != NULL; c = c->next){
		pthread_mutex_lock(&c->lock);
		for(size_t i = 0; i < c->disk_count && c->working; i++){
			if(!c->disks[i].told_vfs){
				vfs_add_disk(&c->disks[i]);
			}
		}
		pthread_mutex_unlock(&c->lock);
	}
}

static void program_gone(cap_id cap){
	for(struct controller *c = controllers; c != NULL; c = c->next){
		pthread_mutex_lock(&c->lock);
		requests_forget(c, cap);
		pthread_mutex_unlock(&c->lock);
	}
	cap_destroy(cap); // (it's ours to free. There's one for each disk that an FS driver has had)
}

// ---- Finding controllers ----
// What devmgr has said about one so far, until it's all there
static struct controller *finding = NULL;

static void device_found(u32 id){
	static u32 count = 0;
	struct controller *c = calloc(1, sizeof(struct controller));
	if(c == NULL){
		printf("NVME: no memory for a controller\n");
		return;
	}
	c->device = id;
	c->number = count++;
	c->next = finding;
	finding = c;
	// (the first of these lets it use memory)
	if(!devmgr_dev_get_info(id, devmgr_mem, 0) || !devmgr_dev_get_info(id, devmgr_cust, PCI_BAR1)
			|| !devmgr_dev_get_info(id, devmgr_irq, DEVMGR_IRQ_MESSAGE)){
		printf("NVME: couldn't ask devmgr about a controller\n");
	}
}

static void got_info(const devmgr_device_get_info *ddgi){
	struct controller **at = &finding;
	while(*at != NULL && (*at)->device != ddgi->Did){
		at = &(*at)->next;
	}
	struct controller *c = *at;
	if(c == NULL){
		return;
	}
	switch(ddgi->dit){
		case devmgr_mem:
			c->base = ddgi->info.start;
			c->size = ddgi->info.length;
			break;
		case devmgr_cust:
			c->is_high = (ddgi->info.start != 0);
			break;
		case devmgr_irq: // (it's the last)
			c->irq = ddgi->info.start;
			*at = c->next;
			if(!controller_start(c)){
				printf("NVME: FAILURE starting a thread\n");
				return;
			}
			c->next = controllers;
			controllers = c;
			break;
		default:
			break;
	}
}

// ---- What disks are asked to do ----
void answer(const struct request *r, u32 count, vfs_disk_read_reply *reply){
	static const u32 types[] = {
		[request_read] = VFS_DISK_READ, [request_write] = VFS_DISK_WRITE, [request_flush] = VFS_DISK_SYNC,
	};
	const size_t size = sizeof(*reply) + ((r->type == request_read && count > 0) ? r->length : 0);
	if(r->from.id == 0){
		return;
	}
	*reply = (vfs_disk_read_reply){
		.header = { types[r->type], size - sizeof(vfs_packet) },
		.localid = r->disk->id,
		.uid = r->uid,
		.count = count,
	};
	if(!ipc_reply(r->from, reply, size, NULL, 0)){
		printf("NVME: couldn't answer an FS driver\n");
	}
}

static struct disk *find(u32 id){
	for(struct controller *c = controllers; c != NULL; c = c->next){
		for(size_t i = 0; c->device == id >> 8 && i < c->disk_count; i++){
			if(c->disks[i].id == id){
				return &c->disks[i];
			}
		}
	}
	return NULL;
}

static bool is_possible(const struct request *r, size_t length){
	const struct disk *d = r->disk;
	return r->type == request_flush || (r->count > 0 && r->count <= VFS_DISK_READ_MAX / d->block_size
		&& r->block < d->blocks && r->count <= d->blocks - r->block
		&& (r->type == request_read || (d->writable && length == r->length)));
}

// (An FS driver only has a cap for us if VFS gave it one). length is how much data there is to write
static void ask(struct request r, u32 id, const void *data, size_t length){
	vfs_disk_read_reply reply;
	struct disk *d = r.disk = find(id);
	if(d == NULL){ // (VFS has never heard of it either)
		printf("NVME: there isn't a disk 0x%x\n", (unsigned)id);
		return;
	}
	pthread_mutex_lock(&d->controller->lock);
	r.length = (r.type != request_flush) ? r.count * d->block_size : 0;
	if(!is_possible(&r, length)){
		answer(&r, 0, &reply);
	}else if(r.type == request_flush && !d->changed && d->flushes == 0){
		answer(&r, d->sync_failed ? 0 : 1, &reply); // (it's done already)
		d->sync_failed = false;
	}else{
		request_add(d->controller, &r, data);
	}
	pthread_mutex_unlock(&d->controller->lock);
}

static void handle_message(cap_id from, const union packet *p, size_t size){
	const bool devmgr = (from.id == devmgr_get_cap().id);
	const u32 type = p->header.type;
	if(devmgr && size == sizeof(p->device) && type == DEVMGR_DRIVER_FIND_DEVICE){
		device_found(p->device.Did);
	}else if(devmgr && size == sizeof(p->info) && type == DEVMGR_DEVICE_GET_INFO){
		got_info(&p->info);
	}else if(devmgr && size == sizeof(p->engine) && type == DEVMGR_DRIVER_ENGINE_CONNECT){
		engine_connected(p->engine.cap);
	}else if(!devmgr && size == sizeof(p->read) && type == VFS_DISK_READ){
		ask((struct request){ .type = request_read, .from = from, .uid = p->read.uid, .block = p->read.block,
			.count = p->read.count }, p->read.localid, NULL, 0);
	}else if(!devmgr && size >= sizeof(p->write) && type == VFS_DISK_WRITE){
		ask((struct request){ .type = request_write, .from = from, .uid = p->write.uid, .block = p->write.block,
			.count = p->write.count }, p->write.localid, p->write.data, size - sizeof(p->write));
	}else if(!devmgr && size == sizeof(p->sync) && type == VFS_DISK_SYNC){
		ask((struct request){ .type = request_flush, .from = from, .uid = p->sync.uid, .count = 1 }, p->sync.localid, NULL, 0);
	}else if(!devmgr && size == sizeof(p->fs) && type == VFS_DISK_FS_DRIVER){
		printf("NVME: an FS driver has disk 0x%x\n", (unsigned)p->fs.localid);
	}else{
		printf("NVME: not handling 0x%x atm\n", (unsigned)type);
	}
}

int main(void){
	if(!devmgr_driv_init("NVMe", "DISK", "STORAGE")
			|| !devmgr_driv_find_class("PCI", DEVMGR_CLASS(1, 8, 2), DEVMGR_CLASS_ALL)){
		printf("NVME: FAILURE telling devmgr about us\n");
		return 1;
	}
	printf("NVME: started\n");
	while(1){
		static union packet p;
		cap_id from = { CAP_ALL };
		const size_t size = ipc_recv(&from, &p, sizeof(p), NULL, 0, true);
		if(size >= sizeof(p.header)){
			handle_message(from, &p, size);
		}else if(size == 0 && from.id != CAP_ALL && from.id != vfs.id && from.id != devmgr_get_cap().id){
			program_gone(from);
		}else{
			yield(); // (NPM's doesn't wait)
		}
	}
}
