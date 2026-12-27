//              ---- registers.h ----
// this source code (making up part of the nvme driver)
// is copyright 2008 ScottNZ LTD, ALL RIGHTS RESERVED
// this code is covered by the BGL (BFOS Global License)

// What the NVM Express base specification says that a controller has, and the commands of the NVM command set

#ifndef nvme_registers_h
#define nvme_registers_h

#include "sys/types.h"

// ---- A controller's registers ----
#define REG_CAP 0x00 // (64 bits: what it can do)
#define CAP_ENTRIES(CAP) (((u32)(CAP) & 0xFFFF) + 1) // the most that a queue can have
#define CAP_TIMEOUT(CAP) ((u32)(CAP) >> 24) // how long it can take to start or stop, in half seconds
#define CAP_STRIDE(CAP) ((u32)((CAP) >> 32) & 0xF) // how far apart the doorbells are: 4 << this
#define CAP_SMALLEST_PAGE(CAP) ((u32)((CAP) >> 48) & 0xF) // 4096 << this
#define REG_VERSION 0x08
#define REG_CONFIG 0x14
#define CONFIG_ENABLE 0x1
#define CONFIG_SIZES ((6 << 16) | (4 << 20)) // a command has 1 << 6 bytes, and its answer has 1 << 4
#define REG_STATUS 0x1C
#define STATUS_READY 0x1
#define STATUS_FATAL 0x2
#define REG_ADMIN_SIZES 0x24
#define REG_ADMIN_COMMANDS 0x28 // (64 bits)
#define REG_ADMIN_ANSWERS 0x30 // (64 bits)
#define REG_DOORBELLS 0x1000

// ---- What's in the queues ----
struct command {
	u8 opcode;
	u8 flags;
	u16 id; // (comes back with the answer)
	u32 namespace;
	u32 reserved[2];
	u64 metadata;
	u64 data[2]; // the page (or part of one) that its data starts in, and the next, or a list of the rest
	u32 words[6]; // (the specification calls these CDW10 to 15)
};
_Static_assert(sizeof(struct command) == 64, "it's always this big");

struct answer {
	u32 result;
	u32 reserved;
	u16 commands_done; // how far it's got in the queue that this was from
	u16 queue;
	u16 id;
	u16 status;
};
_Static_assert(sizeof(struct answer) == 16, "it's always this big");
#define ANSWER_PHASE 0x1 // changes each time around the queue, so it says which ones are new
#define ANSWER_ERROR 0xFFE // (0: it worked)
#define ANSWER_DONT_RETRY 0x8000

// ---- Commands for the first queue ----
#define ADMIN_MAKE_COMMANDS 0x01 // a queue
#define ADMIN_MAKE_ANSWERS 0x05 // (and this is the one that goes with it)
#define QUEUE_TOGETHER 0x1 // its memory is
#define QUEUE_INTERRUPTS 0x2
#define ADMIN_IDENTIFY 0x06
#define IDENTIFY_DISK 0
#define IDENTIFY_CONTROLLER 1
#define IDENTIFY_LIST 2 // which namespaces there are
#define ADMIN_SET_FEATURES 0x09
#define FEATURE_QUEUES 0x07

// ---- and for the others ----
#define IO_FLUSH 0x00
#define IO_WRITE 0x01
#define IO_READ 0x02

#endif
