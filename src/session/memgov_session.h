/* Shared C session I/O for QNX and the PC Studio. No controller commands. */
#ifndef MEMGOV_SESSION_H
#define MEMGOV_SESSION_H
#include <stddef.h>
#include <stdint.h>

#define MGS_LINE_MAX (256 * 1024)
#define MGS_ERROR_MAX 256
typedef struct mgs_reader mgs_reader;
typedef struct mgs_recorder mgs_recorder;
typedef struct mgs_store mgs_store;

/* Error buffers have MGS_ERROR_MAX bytes. Returned text stays owned by its
 * reader/store, except report JSON, which the caller releases with mgs_free. */
void mgs_free(void *p);
void mgs_stamp(uint64_t unix_seconds, char out[32]);
mgs_reader *mgs_read_open(const char *path, char *error);
int mgs_read_next(mgs_reader *r, const char **line, uint64_t *t_ns, char *error);
void mgs_read_close(mgs_reader *r);
uint64_t mgs_replay_delay(uint64_t previous, uint64_t current, double speed);

mgs_recorder *mgs_record_open(const char *base, const char *name, const char *meta, char *error);
const char *mgs_record_dir(const mgs_recorder *r);
int mgs_record_write(mgs_recorder *r, const char *line, char *error);
int mgs_record_finish(mgs_recorder *r, const char *extra, char *error);
void mgs_record_close(mgs_recorder *r);
char *mgs_report(const char *path, char *error);

/* Bounded raw record history, plus the 360 most recent samples for the planner.
 * Externally synchronized: Studio already holds its store mutex. */
mgs_store *mgs_store_new(void);
void mgs_store_free(mgs_store *s);
int mgs_store_push(mgs_store *s, const char *line, char *error);
uint64_t mgs_store_base(const mgs_store *s);
uint64_t mgs_store_end(const mgs_store *s);
const char *mgs_store_at(const mgs_store *s, uint64_t index);
size_t mgs_store_samples(const mgs_store *s);
const char *mgs_store_sample(const mgs_store *s, size_t index);
const char *mgs_store_hello(const mgs_store *s);
const char *mgs_store_start(const mgs_store *s);
uint64_t mgs_store_time(const mgs_store *s);
#endif
