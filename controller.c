//              ---- controller.c ----
// this source code (making up part of the nvme driver)
// is copyright 2008 ScottNZ LTD, ALL RIGHTS RESERVED
// this code is covered by the BGL (BFOS Global License)

// Starting a controller, its queues, and its interrupts

#include <stddef.h>
#include "stdio.h"
#include "string.h"
#include "sys/os.h"
#include "extra/dma.h"
#include "extra/threads.h"
#include "devmgr/devmgr.h"

#include "nvme.h"

#define THREAD_STACK 0x4000
#define CHECK_TIME 500 // (in ms)

u64 now(void){
	u64 time = 0;
	get_time(&time);
	return time;
}

// What's been written to memory has to be there before the controller's told about it. (x86 writes
// in order, and reads in order: it's just the compiler that wouldn't)
static void barrier(void){
	__atomic_signal_fence(__ATOMIC_SEQ_CST);
}

// ---- Queues ----
static void queue_init(struct controller *c, struct queue *q, u32 number){
	memset(&c->shared->queues[number], 0, sizeof(struct queue_memory));
	*q = (struct queue){
		.memory = &c->shared->queues[number],
		.physical = c->physical + offsetof(struct shared, queues) + number * sizeof(struct queue_memory),
		.number = number,
		.phase = ANSWER_PHASE,
	};
}

static u32 answers_address(const struct queue *q){
	return q->physical + offsetof(struct queue_memory, answers);
}

void queue_add(const struct controller *c, struct queue *q, const struct command *command){
	q->memory->commands[q->next_command] = *command;
	q->next_command = (q->next_command + 1) % QUEUE_LENGTH;
	barrier();
	reg_set(c, REG_DOORBELLS + q->number * 2 * c->stride, q->next_command);
}

bool queue_take(struct queue *q, struct answer *a){
	const struct answer *next = &q->memory->answers[q->next_answer];
	const u16 status = *(const volatile u16 *)&next->status;
	if((status & ANSWER_PHASE) != q->phase){
		return false;
	}
	barrier();
	*a = *next;
	if(++q->next_answer == QUEUE_LENGTH){
		q->next_answer = 0;
		q->phase ^= ANSWER_PHASE;
	}
	return true;
}

void queue_taken(const struct controller *c, const struct queue *q){
	reg_set(c, REG_DOORBELLS + (q->number * 2 + 1) * c->stride, q->next_answer);
}

bool admin_command(struct controller *c, struct command *command, u32 *result){
	struct answer a;
	command->id++; // (there's only one at once)
	queue_add(c, &c->admin, command);
	const u64 start = now();
	for(u32 i = 0; !queue_take(&c->admin, &a); i++){
		if(now() - start > 10 * SECOND){
			printf("NVME: controller %u didn't answer command 0x%x\n", (unsigned)c->number, command->opcode);
			return false;
		}
		if(i < 1000){
			yield();
		}else{
			thread_sleep(10);
		}
	}
	queue_taken(c, &c->admin);
	if(a.status & ANSWER_ERROR){
		printf("NVME: controller %u can't do command 0x%x (0x%x)\n", (unsigned)c->number, command->opcode, a.status >> 1);
		return false;
	}
	if(result != NULL){
		*result = a.result;
	}
	return true;
}

// ---- Starting and stopping ----
// Wait until it's ready, or isn't
static bool wait_ready(const struct controller *c, bool ready){
	const u64 start = now();
	while(((reg_get(c, REG_STATUS) & STATUS_READY) != 0) != ready){
		if(now() - start > c->start_time || (ready && (reg_get(c, REG_STATUS) & STATUS_FATAL))){
			return false;
		}
		thread_sleep(10);
	}
	return true;
}

static bool stop(const struct controller *c){
	const u32 config = reg_get(c, REG_CONFIG);
	if(config & CONFIG_ENABLE){
		wait_ready(c, true); // (it can't be stopped while it's starting)
		reg_set(c, REG_CONFIG, config & ~CONFIG_ENABLE);
	}
	return wait_ready(c, false);
}

static bool make_queues(struct controller *c){
	struct command queues = {
		.opcode = ADMIN_SET_FEATURES,
		.words = { FEATURE_QUEUES, 0 }, // (just the one, and it's one less)
	};
	struct command answers = {
		.opcode = ADMIN_MAKE_ANSWERS,
		.data = { answers_address(&c->io) },
		.words = { (QUEUE_LENGTH - 1) << 16 | c->io.number, QUEUE_TOGETHER | QUEUE_INTERRUPTS },
	};
	struct command commands = {
		.opcode = ADMIN_MAKE_COMMANDS,
		.data = { c->io.physical },
		.words = { (QUEUE_LENGTH - 1) << 16 | c->io.number, c->io.number << 16 | QUEUE_TOGETHER },
	};
	return admin_command(c, &queues, NULL) && admin_command(c, &answers, NULL) && admin_command(c, &commands, NULL);
}

bool controller_reset(struct controller *c){
	if(!stop(c)){
		printf("NVME: controller %u won't stop\n", (unsigned)c->number);
		return false;
	}
	queue_init(c, &c->admin, 0);
	queue_init(c, &c->io, 1);
	reg_set(c, REG_ADMIN_SIZES, (QUEUE_LENGTH - 1) << 16 | (QUEUE_LENGTH - 1));
	reg_set(c, REG_ADMIN_COMMANDS, c->admin.physical);
	reg_set(c, REG_ADMIN_COMMANDS + 4, 0);
	reg_set(c, REG_ADMIN_ANSWERS, answers_address(&c->admin));
	reg_set(c, REG_ADMIN_ANSWERS + 4, 0);
	reg_set(c, REG_CONFIG, CONFIG_SIZES);
	reg_set(c, REG_CONFIG, CONFIG_SIZES | CONFIG_ENABLE);
	if(!wait_ready(c, true)){
		printf("NVME: controller %u won't start\n", (unsigned)c->number);
		return false;
	}
	return make_queues(c);
}

static bool find_registers(struct controller *c){
	if(c->base == 0 || c->is_high || c->size < 2 * PAGE){
		printf("NVME: can't use controller %u (registers at 0x%x%s)\n", (unsigned)c->number, (unsigned)c->base,
			c->is_high ? " and above 4 GB" : "");
		return false;
	}
	c->registers = palloc(c->base, 2 * PAGE);
	c->shared = dma_alloc((sizeof(struct shared) + PAGE - 1) & ~(size_t)(PAGE - 1), &c->physical);
	if(c->registers == NULL || c->shared == NULL){
		printf("NVME: no memory for controller %u\n", (unsigned)c->number);
		return false;
	}
	const u32 version = reg_get(c, REG_VERSION);
	const u64 cap = reg_get(c, REG_CAP) | (u64)reg_get(c, REG_CAP + 4) << 32;
	c->stride = 4u << CAP_STRIDE(cap);
	c->start_time = (CAP_TIMEOUT(cap) + 1) * (SECOND / 2);
	// (the last of our 4 doorbells has to be in the second page)
	if(version == 0xFFFFFFFF || CAP_SMALLEST_PAGE(cap) != 0 || CAP_ENTRIES(cap) < QUEUE_LENGTH || c->stride * 4 > PAGE){
		printf("NVME: can't use controller %u (version 0x%x, 0x%x%08x)\n", (unsigned)c->number, (unsigned)version,
			(unsigned)(cap >> 32), (unsigned)cap);
		return false;
	}
	printf("NVME: controller %u is version %u.%u, and has IRQ %u\n", (unsigned)c->number, (unsigned)(version >> 16),
		(unsigned)(version >> 8 & 0xFF), c->irq);
	return true;
}

// ---- Its threads ----
// If there's an interrupt that we don't get, or something takes too long. And disks are flushed here
static void checker(void *param){
	struct controller *c = param;
	bool working = true;
	while(working){
		thread_sleep(CHECK_TIME);
		pthread_mutex_lock(&c->lock);
		requests_finished(c);
		requests_check(c);
		for(size_t i = 0; i < c->disk_count && c->working; i++){
			disk_tidy(&c->disks[i]);
		}
		working = c->working;
		pthread_mutex_unlock(&c->lock);
	}
}

static void run(void *param){
	struct controller *c = param;
	pthread_mutex_lock(&c->lock);
	c->working = find_registers(c) && controller_reset(c);
	if(c->working){
		devmgr_dev_was_reset(c->device);
		disks_find(c);
	}
	bool working = c->working;
	pthread_mutex_unlock(&c->lock);
	if(working && create_thread(checker, c, THREAD_STACK).id == 0){
		printf("NVME: FAILURE making a thread\n");
	}
	while(working){
		if(c->irq == 0 || !wait_irq(c->irq)){
			thread_sleep(10); // (it's slow, but it works)
		}
		pthread_mutex_lock(&c->lock);
		requests_finished(c); // (there aren't any, if it was for another device)
		working = c->working;
		pthread_mutex_unlock(&c->lock);
	}
}

bool controller_start(struct controller *c){
	return pthread_mutex_init(&c->lock, NULL) == 0 && pthread_cond_init(&c->slot_free, NULL) == 0
		&& create_thread(run, c, THREAD_STACK).id != 0;
}
