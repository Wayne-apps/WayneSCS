#include <stdio.h>
#include <stdint.h>

#define DATA_SIZE 2048
#define MAX_QUEUES 64

/* 
   Each data block will store up to 24 bytes.
   The rest is used for "next" pointer and minor padding.
   2048 bytes gives us around ~70 blocks, which is fine for the constraints.
*/
#define BLOCK_DATA_SIZE 24
#define NO_BLOCK 0xFF

typedef struct Q Q;

/* Provided by the environment, never returns */
extern void on_out_of_memory();
extern void on_illegal_operation();

/* 
   Global storage (as required).
   Everything must fit into this array.
*/
static unsigned char data[DATA_SIZE];

/* 
   Layout inside 'data':
   [ GlobalMeta | Q[64] | Blocks... ]
*/

typedef struct {
    uint8_t free_block;   /* head index of free list or NO_BLOCK */
    uint8_t initialized;  /* flag to avoid reinitialization */
} GlobalMeta;

struct Q {
    uint8_t head_block;   /* first block of queue */
    uint8_t tail_block;   /* last block of queue */
    uint8_t head_pos;     /* read position inside head block */
    uint8_t tail_pos;     /* write position inside tail block */
    uint8_t in_use;       /* whether this queue slot is taken */
    uint8_t pad;          /* unused, just alignment */
};

typedef struct {
    uint8_t next; /* next block in queue or free list */
    uint8_t pad;  /* unused */
    unsigned char bytes[BLOCK_DATA_SIZE];
} Block;

/* ---- Helpers to access regions inside data[] ---- */

static GlobalMeta* meta_ptr() {
    return (GlobalMeta*)data;
}

static Q* queue_array() {
    return (Q*)(data + sizeof(GlobalMeta));
}

#define QUEUES_REGION_SIZE (MAX_QUEUES * (int)sizeof(Q))
#define BLOCK_REGION_OFFSET (sizeof(GlobalMeta) + QUEUES_REGION_SIZE)
#define BLOCK_STRIDE ((int)sizeof(Block))
#define BLOCK_COUNT ((DATA_SIZE - BLOCK_REGION_OFFSET) / BLOCK_STRIDE)

static Block* block_ptr(uint8_t index) {
    return (Block*)(data + BLOCK_REGION_OFFSET + index * BLOCK_STRIDE);
}

/* ---- Internal system initialization ---- */

static void init_system() {
    GlobalMeta* m = meta_ptr();
    if (m->initialized) return;

    m->initialized = 1;
    m->free_block = 0;

    /* init queue table */
    Q* qs = queue_array();
    for (int i = 0; i < MAX_QUEUES; ++i) {
        qs[i].in_use = 0;
        qs[i].head_block = NO_BLOCK;
        qs[i].tail_block = NO_BLOCK;
        qs[i].head_pos = 0;
        qs[i].tail_pos = 0;
        qs[i].pad = 0;
    }

    /* init free block list */
    for (uint8_t i = 0; i < BLOCK_COUNT; ++i) {
        Block* b = block_ptr(i);
        b->next = (i + 1 < BLOCK_COUNT) ? (i + 1) : NO_BLOCK;
    }
}

/* ---- Block allocation helpers ---- */

static uint8_t alloc_block() {
    GlobalMeta* m = meta_ptr();
    uint8_t idx = m->free_block;
    if (idx == NO_BLOCK) {
        on_out_of_memory();
    }
    Block* b = block_ptr(idx);
    m->free_block = b->next;
    b->next = NO_BLOCK;
    return idx;
}

static void free_block(uint8_t idx) {
    GlobalMeta* m = meta_ptr();
    Block* b = block_ptr(idx);
    b->next = m->free_block;
    m->free_block = idx;
}

/* ---- Public API ---- */

Q* create_queue() {
    init_system();

    Q* qs = queue_array();
    for (int i = 0; i < MAX_QUEUES; ++i) {
        if (!qs[i].in_use) {
            qs[i].in_use = 1;
            qs[i].head_block = NO_BLOCK;
            qs[i].tail_block = NO_BLOCK;
            qs[i].head_pos = 0;
            qs[i].tail_pos = 0;
            return &qs[i];
        }
    }

    /* No free slots left */
    on_out_of_memory();
    return NULL; /* unreachable */
}

void destroy_queue(Q* q) {
    if (!q || !q->in_use) {
        on_illegal_operation();
    }

    init_system();

    uint8_t blk = q->head_block;
    while (blk != NO_BLOCK) {
        Block* b = block_ptr(blk);
        uint8_t nxt = b->next;
        free_block(blk);
        blk = nxt;
    }

    q->in_use = 0;
    q->head_block = NO_BLOCK;
    q->tail_block = NO_BLOCK;
    q->head_pos = 0;
    q->tail_pos = 0;
}

void enqueue_byte(Q* q, unsigned char byte) {
    if (!q || !q->in_use) {
        on_illegal_operation();
    }

    init_system();

    /* allocate first block if queue is empty */
    if (q->head_block == NO_BLOCK) {
        uint8_t b = alloc_block();
        q->head_block = q->tail_block = b;
        q->head_pos = 0;
        q->tail_pos = 0;
    }

    Block* tail = block_ptr(q->tail_block);

    /* need a new block if the current one is full */
    if (q->tail_pos >= BLOCK_DATA_SIZE) {
        uint8_t b = alloc_block();
        tail->next = b;
        q->tail_block = b;
        q->tail_pos = 0;
        tail = block_ptr(b);
    }

    tail->bytes[q->tail_pos++] = byte;
}

unsigned char dequeue_byte(Q* q) {
    if (!q || !q->in_use) {
        on_illegal_operation();
    }

    init_system();

    if (q->head_block == NO_BLOCK) {
        on_illegal_operation();
    }

    Block* head = block_ptr(q->head_block);

    /* sanity checks: cannot read past tail in single-block queue */
    if (q->head_block == q->tail_block) {
        if (q->head_pos >= q->tail_pos) {
            on_illegal_operation();
        }
    } else {
        if (q->head_pos >= BLOCK_DATA_SIZE) {
            on_illegal_operation();
        }
    }

    unsigned char value = head->bytes[q->head_pos++];

    /* queue becomes empty */
    if (q->head_block == q->tail_block &&
        q->head_pos == q->tail_pos)
    {
        uint8_t old = q->head_block;
        free_block(old);

        q->head_block = NO_BLOCK;
        q->tail_block = NO_BLOCK;
        q->head_pos = 0;
        q->tail_pos = 0;
        return value;
    }

    /* head block fully consumed */
    if (q->head_pos >= BLOCK_DATA_SIZE) {
        uint8_t old = q->head_block;
        uint8_t nxt = head->next;

        if (nxt == NO_BLOCK) {
            on_illegal_operation();
        }

        q->head_block = nxt;
        q->head_pos = 0;
        free_block(old);
    }

    return value;
}


void on_out_of_memory(void) {
    fprintf(stderr, "Out of memory\n");
    // exit or abort
    while (1) {}
}

void on_illegal_operation(void) {
    fprintf(stderr, "Illegal operation\n");
    while (1) {}
}

int main(void) {
    Q *q0 = create_queue();
    enqueue_byte(q0, 0);
    enqueue_byte(q0, 1);
    Q *q1 = create_queue();
    enqueue_byte(q1, 3);
    enqueue_byte(q0, 2);
    enqueue_byte(q1, 4);
    printf("%d", dequeue_byte(q0));
    printf("%d\n", dequeue_byte(q0));
    enqueue_byte(q0, 5);
    enqueue_byte(q1, 6);
    printf("%d", dequeue_byte(q0));
    printf("%d\n", dequeue_byte(q0));
    destroy_queue(q0);
    printf("%d", dequeue_byte(q1));
    printf("%d", dequeue_byte(q1));
    printf("%d\n", dequeue_byte(q1));
    destroy_queue(q1);
    return 0;
}