//              ---- disk.c ----
// this source code (making up part of the nvme driver)
// is copyright 2008 ScottNZ LTD, ALL RIGHTS RESERVED
// this code is covered by the BGL (BFOS Global License)

// Which disks a controller has, and having them keep what's been written

#include <stddef.h>
#include "stdio.h"
#include "string.h"

#include "nvme.h"

// Where things are in what it says about itself
#define CONTROLLER_MODEL 24
#define MODEL_LENGTH 40
#define CONTROLLER_COUNT 516 // the most namespaces there could be (32 bits)
#define CONTROLLER_CACHE 525
// and about a disk
#define DISK_BLOCKS 0 // (64 bits)
#define DISK_FORMAT 26 // which of the ones below it has
#define DISK_ATTRIBUTES 99
#define ATTRIBUTE_READ_ONLY 0x1
#define DISK_FORMATS 128 // (32 bits each)
#define FORMAT_METADATA(F) ((F) & 0xFFFF) // more bytes for each block, that we've got no use for
#define FORMAT_SHIFT(F) ((F) >> 16 & 0xFF) // its blocks have 1 << this bytes

static u32 get32(const u8 *from){
	u32 value;
	memcpy(&value, from, sizeof(value));
	return value;
}

static const u8 *identify(struct controller *c, u32 what, u32 namespace){
	struct command command = {
		.opcode = ADMIN_IDENTIFY,
		.namespace = namespace,
		.data = { c->physical + offsetof(struct shared, identity) },
		.words = { what },
	};
	memset(c->shared->identity, 0, PAGE);
	return admin_command(c, &command, NULL) ? c->shared->identity : NULL;
}

static void add_disk(struct controller *c, u32 namespace){
	const u8 *said = identify(c, IDENTIFY_DISK, namespace);
	if(said == NULL){
		return;
	}
	const u64 blocks = get32(said + DISK_BLOCKS) | (u64)get32(said + DISK_BLOCKS + 4) << 32;
	const u32 format = get32(said + DISK_FORMATS + (said[DISK_FORMAT] & 0xF) * 4);
	const u32 shift = FORMAT_SHIFT(format);
	if(blocks == 0){
		return; // (there isn't one)
	}
	if(shift < 9 || shift > 12 || FORMAT_METADATA(format) != 0){
		printf("NVME: can't use controller %u's disk %u (its blocks have 1 << %u bytes, and %u more)\n", (unsigned)c->number,
			(unsigned)namespace, (unsigned)shift, (unsigned)FORMAT_METADATA(format));
		return;
	}
	if(c->disk_count == MAX_DISKS || namespace > 0xFF){
		printf("NVME: controller %u has too many disks for us\n", (unsigned)c->number);
		return;
	}
	struct disk *d = &c->disks[c->disk_count++];
	*d = (struct disk){
		.controller = c,
		.id = c->device << 8 | namespace,
		.namespace = namespace,
		.blocks = blocks,
		.block_size = 1u << shift,
		.writable = !(said[DISK_ATTRIBUTES] & ATTRIBUTE_READ_ONLY),
	};
	printf("NVME: controller %u's disk %u has %u MiB, in blocks of %u bytes%s\n", (unsigned)c->number, (unsigned)namespace,
		(unsigned)(blocks >> (20 - shift)), (unsigned)d->block_size, d->writable ? "" : ", and is read-only");
	vfs_add_disk(d);
}

void disks_find(struct controller *c){
	const u8 *said = identify(c, IDENTIFY_CONTROLLER, 0);
	if(said == NULL){
		return;
	}
	char model[MODEL_LENGTH + 1];
	size_t length = 0;
	for(size_t i = 0; i < MODEL_LENGTH; i++){
		const char ch = said[CONTROLLER_MODEL + i];
		model[i] = (ch >= ' ' && ch < 127) ? ch : ' ';
		length = (model[i] != ' ') ? i + 1 : length;
	}
	model[length] = '\0';
	c->has_cache = (said[CONTROLLER_CACHE] & 1) != 0;
	const u32 count = get32(said + CONTROLLER_COUNT);
	printf("NVME: controller %u is a '%s'%s\n", (unsigned)c->number, model, c->has_cache ? ", with a cache" : "");
	u32 list[MAX_DISKS + 1] = { 0 };
	const bool has_list = reg_get(c, REG_VERSION) >= 0x10100; // (1.1)
	said = has_list ? identify(c, IDENTIFY_LIST, 0) : NULL;
	for(u32 i = 0; i < MAX_DISKS + 1; i++){
		list[i] = (said != NULL) ? get32(said + i * 4) : (i < count) ? i + 1 : 0;
	}
	for(u32 i = 0; i < MAX_DISKS + 1 && list[i] != 0; i++){
		add_disk(c, list[i]);
	}
}

// It takes a while, so it isn't done for each write
void disk_tidy(struct disk *d){
	if(!d->changed){
		d->next_flush = now() + SECOND;
	}else if(now() >= d->next_flush && d->flushes == 0 && d->controller->used != ALL_SLOTS){
		// (this can't wait for one, as this thread's the one that notices if they're stuck)
		request_add(d->controller, &(struct request){ .type = request_flush, .disk = d, .count = 1 }, NULL);
		d->next_flush = now() + SECOND;
	}
}
