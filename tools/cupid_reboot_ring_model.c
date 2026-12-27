/*
 * cupid reboot(2) attribution model (host only, no kernel headers).
 *
 * This repeats the state machine of the kernel diagnostic in
 * bsd/kern/kern_shutdown.c so the designs can be compared on the same trace:
 * the old global last-writer cannot name the system_inshutdown CAS winner,
 * the per-request ring plus the post-CAS winner snapshot can, and a reader
 * that skips the second sequence check can report a slot reused mid-read.
 *
 *   cc -std=c11 -Wall -Wextra -Werror -O2 tools/cupid_reboot_ring_model.c
 *   ./a.out --design=ring --scenario=win_then_busy
 *   ./a.out --design=ring-single-read --scenario=reused_mid_read
 *   ./a.out --design=last-writer --scenario=win_then_busy
 *
 * It is a model, not kernel evidence.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CUPID_RB_SLOTS 4
#define CUPID_RB_COMM  20

enum {
	CUPID_RB_ENTERED = 0,
	CUPID_RB_WIN,
	CUPID_RB_BUSY,
	CUPID_RB_QUICK,
};

struct cupid_rb_rec {
	uint64_t seq;
	uint64_t howto;
	uint64_t pid;
	char     comm[CUPID_RB_COMM];
	uint64_t lr;
	uint64_t caller;
	uint64_t caller2;
	uint32_t state;
	char     sg;
	uint64_t thr;
};

struct model {
	int      ring;
	int      recheck;
	int      tear_slot;
	int      tear_done;
	struct cupid_rb_rec slots[CUPID_RB_SLOTS];
	struct cupid_rb_rec winner;
	int      winner_valid;
	unsigned orphan;
	struct cupid_rb_rec last;
	uint64_t next_seq;
	int      latch_valid;
	uint64_t latch_seq;
	int      init_signaled;
	uint64_t panic_thr;
};

static void
model_note(struct model *m, uint64_t howto, uint64_t pid, const char *comm,
    uint64_t thr, uint64_t lr, uint64_t caller, uint64_t caller2)
{
	struct cupid_rb_rec rec;

	memset(&rec, 0, sizeof(rec));
	rec.seq = ++m->next_seq;
	rec.howto = howto;
	rec.pid = pid;
	strncpy(rec.comm, comm, sizeof(rec.comm) - 1);
	rec.lr = lr;
	rec.caller = caller;
	rec.caller2 = caller2;
	rec.thr = thr;
	rec.state = CUPID_RB_ENTERED;
	if (!m->latch_valid) {
		rec.sg = '-';
	} else if (rec.seq <= m->latch_seq) {
		rec.sg = '0';
	} else if (m->init_signaled) {
		rec.sg = '1';
	} else {
		rec.sg = 'N';
	}
	if (m->ring) {
		m->slots[rec.seq % CUPID_RB_SLOTS] = rec;
	} else {
		m->last = rec;
	}
}

/*
 * Copy one slot the way cupid_rb_read() does: read seq, copy the record,
 * then read seq again and reject the copy if the slot was reused in between.
 * A design with recheck == 0 keeps the copy, which is what the unaudited
 * single-read reader would print.
 */
static int
model_read(struct model *m, unsigned i, struct cupid_rb_rec *dst)
{
	struct cupid_rb_rec *src = &m->slots[i];
	uint64_t seq = src->seq;

	if (seq == 0) {
		return 0;
	}
	*dst = *src;
	if ((int)i == m->tear_slot && !m->tear_done) {
		/* A later request reuses this slot between the two seq reads. */
		m->tear_done = 1;
		memset(src, 0, sizeof(*src));
		src->seq = seq + 1000;
		strcpy(src->comm, "reuse");
		src->state = CUPID_RB_ENTERED;
		src->thr = 3;
	}
	if (m->recheck && src->seq != seq) {
		return 0;
	}
	return 1;
}

static void
model_mark(struct model *m, uint32_t state, uint64_t thr)
{
	struct cupid_rb_rec rec;
	int idx = -1;
	uint64_t best = 0;
	unsigned i;

	if (!m->ring) {
		return;
	}
	for (i = 0; i < CUPID_RB_SLOTS; i++) {
		if (!model_read(m, i, &rec) || rec.state != CUPID_RB_ENTERED || rec.thr != thr) {
			continue;
		}
		if (idx < 0 || rec.seq > best) {
			best = rec.seq;
			idx = (int)i;
		}
	}
	if (idx < 0) {
		if (state == CUPID_RB_WIN) {
			m->orphan++;
		}
		return;
	}
	if (state == CUPID_RB_WIN) {
		rec.state = CUPID_RB_WIN;
		m->winner = rec;
		m->winner_valid = 1;
	}
	m->slots[idx].state = state;
}

static void
model_latch(struct model *m)
{
	if (!m->latch_valid) {
		m->latch_seq = m->next_seq;
		m->latch_valid = 1;
	}
}

static void
model_sigterm(struct model *m)
{
	m->init_signaled = 1;
}

static char
sg_char(char sg)
{
	return sg != 0 ? sg : '-';
}

static void
model_report(struct model *m, char *buf, size_t size)
{
	struct cupid_rb_rec win, rec, rej[CUPID_RB_SLOTS], tmp;
	uint64_t win_seq = 0;
	unsigned nrej = 0, i, j;
	int have = 0;
	size_t used = 0;
	int n;

	if (!m->ring) {
		snprintf(buf, size, "last s=%llu h=%llx p=%llu c=%s l=%llx a=%llx a2=%llx g=%c",
		    (unsigned long long)m->last.seq, (unsigned long long)m->last.howto,
		    (unsigned long long)m->last.pid, m->last.comm,
		    (unsigned long long)m->last.lr, (unsigned long long)m->last.caller,
		    (unsigned long long)m->last.caller2, sg_char(m->last.sg));
		return;
	}
	if (m->winner_valid) {
		win = m->winner;
		have = 1;
	} else {
		unsigned nwin = 0;

		for (i = 0; i < CUPID_RB_SLOTS; i++) {
			if (!model_read(m, i, &rec) || rec.state != CUPID_RB_WIN) {
				continue;
			}
			win = rec;
			nwin++;
		}
		have = (nwin == 1);
	}
	if (have) {
		win_seq = win.seq;
		n = snprintf(buf, size,
		    "%s s=%llu h=%llx p=%llu c=%s l=%llx a=%llx a2=%llx g=%c w=%d",
		    win.thr == m->panic_thr ? "win" : "win=other",
		    (unsigned long long)win.seq, (unsigned long long)win.howto,
		    (unsigned long long)win.pid, win.comm,
		    (unsigned long long)win.lr, (unsigned long long)win.caller,
		    (unsigned long long)win.caller2, sg_char(win.sg),
		    win.thr == m->panic_thr);
	} else {
		n = snprintf(buf, size, "win=unknown orphan=%u", m->orphan);
	}
	if (n < 0) {
		n = 0;
	}
	used = (size_t)n < size ? (size_t)n : size - 1;
	for (i = 0; i < CUPID_RB_SLOTS; i++) {
		if (!model_read(m, i, &rec)) {
			continue;
		}
		if (rec.state != CUPID_RB_BUSY && rec.state != CUPID_RB_QUICK) {
			continue;
		}
		if (have && rec.seq == win_seq) {
			continue;
		}
		rej[nrej++] = rec;
	}
	for (i = 0; i < nrej; i++) {
		for (j = i + 1; j < nrej; j++) {
			if (rej[j].seq > rej[i].seq) {
				tmp = rej[i];
				rej[i] = rej[j];
				rej[j] = tmp;
			}
		}
	}
	for (i = 0; i < nrej && i < 3; i++) {
		if (used + 1 >= size) {
			break;
		}
		n = snprintf(buf + used, size - used,
		    " rej s=%llu h=%llx p=%llu c=%s t=%c g=%c",
		    (unsigned long long)rej[i].seq, (unsigned long long)rej[i].howto,
		    (unsigned long long)rej[i].pid, rej[i].comm,
		    rej[i].state == CUPID_RB_QUICK ? 'q' : 'b', sg_char(rej[i].sg));
		if (n < 0) {
			break;
		}
		used += (size_t)n;
		if (used >= size) {
			buf[size - 1] = '\0';
			break;
		}
	}
}

static void
note(struct model *m, uint64_t howto, uint64_t pid, const char *comm, uint64_t thr)
{
	model_note(m, howto, pid, comm, thr, 0x1b0a1b2c0ULL + thr,
	    0x100df729cULL + thr, 0x100e0cd9cULL + thr);
}

static int
scenario(const char *name, const char *design, int ring, int recheck)
{
	struct model m;
	char buf[512];
	unsigned i;

	memset(&m, 0, sizeof(m));
	m.ring = ring;
	m.recheck = recheck;
	m.tear_slot = -1;
	m.panic_thr = 1;

	if (strcmp(name, "win_then_busy") == 0) {
		note(&m, 0, 1, "launchd", 1);
		model_mark(&m, CUPID_RB_WIN, 1);
		model_latch(&m);
		model_sigterm(&m);
		note(&m, 0, 1, "launchd", 1);
		model_mark(&m, CUPID_RB_BUSY, 1);
	} else if (strcmp(name, "two_threads") == 0) {
		m.panic_thr = 42;
		note(&m, 0x80000000ULL, 42, "backboardd", 42);
		model_mark(&m, CUPID_RB_WIN, 42);
		note(&m, 0, 1, "launchd", 1);
		model_mark(&m, CUPID_RB_BUSY, 1);
	} else if (strcmp(name, "quick_loser") == 0) {
		note(&m, 0, 1, "launchd", 1);
		model_mark(&m, CUPID_RB_WIN, 1);
		model_latch(&m);
		model_sigterm(&m);
		note(&m, 0x400, 1, "launchd", 1);
		model_mark(&m, CUPID_RB_QUICK, 1);
	} else if (strcmp(name, "five_requests") == 0) {
		note(&m, 0, 1, "launchd", 1);
		model_mark(&m, CUPID_RB_WIN, 1);
		for (i = 0; i < 4; i++) {
			note(&m, 0, 1, "launchd", 1);
			model_mark(&m, CUPID_RB_BUSY, 1);
		}
	} else if (strcmp(name, "winner_evicted") == 0) {
		note(&m, 0, 1, "launchd", 1);
		model_mark(&m, CUPID_RB_WIN, 1);
		for (i = 0; i < 5; i++) {
			note(&m, 0, 1, "launchd", 1);
			model_mark(&m, CUPID_RB_BUSY, 1);
		}
	} else if (strcmp(name, "no_init_sigterm") == 0) {
		note(&m, 0, 1, "launchd", 1);
		model_mark(&m, CUPID_RB_WIN, 1);
		model_latch(&m);
		note(&m, 0, 1, "launchd", 1);
		model_mark(&m, CUPID_RB_BUSY, 1);
	} else if (strcmp(name, "unset_latch") == 0) {
		note(&m, 0, 1, "launchd", 1);
		model_mark(&m, CUPID_RB_WIN, 1);
		note(&m, 0, 1, "launchd", 1);
		model_mark(&m, CUPID_RB_BUSY, 1);
	} else if (strcmp(name, "cleared_slot") == 0) {
		/* An untouched slot is all zeroes: no seq, so it is never reported. */
		note(&m, 0, 1, "launchd", 1);
		model_mark(&m, CUPID_RB_WIN, 1);
		memset(&m.slots[2], 0, sizeof(m.slots[2]));
		strcpy(m.slots[2].comm, "cleared");
		m.slots[2].state = CUPID_RB_BUSY;
	} else if (strcmp(name, "reused_mid_read") == 0) {
		/*
		 * seq 2 (slot 2) is a BUSY loser; the reader copies it and a
		 * later request reuses that slot before the second seq load.
		 */
		note(&m, 0, 1, "launchd", 1);
		model_mark(&m, CUPID_RB_WIN, 1);
		note(&m, 0, 1, "launchd", 1);
		model_mark(&m, CUPID_RB_BUSY, 1);
		m.tear_slot = 2;
	} else if (strcmp(name, "non_winner_panic") == 0) {
		m.panic_thr = 2;
		note(&m, 0, 1, "launchd", 1);
		model_mark(&m, CUPID_RB_WIN, 1);
		note(&m, 0, 1, "launchd", 2);
		model_mark(&m, CUPID_RB_BUSY, 2);
	} else if (strcmp(name, "budget") == 0) {
		m.next_seq = 18446744073709551610ULL;
		model_note(&m, UINT64_MAX, UINT64_MAX, "ccccccccccccccccccc", 1,
		    UINT64_MAX, UINT64_MAX, UINT64_MAX);
		model_mark(&m, CUPID_RB_WIN, 1);
		for (i = 0; i < 3; i++) {
			model_note(&m, UINT64_MAX, UINT64_MAX, "ccccccccccccccccccc", 1,
			    UINT64_MAX, UINT64_MAX, UINT64_MAX);
			model_mark(&m, CUPID_RB_BUSY, 1);
		}
	} else {
		return 0;
	}
	model_report(&m, buf, sizeof(buf));
	printf("design=%s\n", design);
	printf("%s\n", buf);
	printf("end\n");
	return 1;
}

int
main(int argc, char **argv)
{
	const char *design = "ring", *scenario_name = NULL;
	int ring = 1;
	int recheck = 1;
	int i;

	for (i = 1; i < argc; i++) {
		if (strncmp(argv[i], "--design=", 9) == 0) {
			design = argv[i] + 9;
		} else if (strncmp(argv[i], "--scenario=", 11) == 0) {
			scenario_name = argv[i] + 11;
		} else {
			fprintf(stderr, "unknown argument: %s\n", argv[i]);
			return 2;
		}
	}
	if (strcmp(design, "ring") == 0) {
		ring = 1;
		recheck = 1;
	} else if (strcmp(design, "ring-single-read") == 0) {
		ring = 1;
		recheck = 0;
	} else if (strcmp(design, "last-writer") == 0) {
		ring = 0;
	} else {
		fprintf(stderr, "design must be ring, ring-single-read or last-writer\n");
		return 2;
	}
	if (scenario_name == NULL) {
		fprintf(stderr, "usage: %s --design=ring|ring-single-read|last-writer --scenario=NAME\n", argv[0]);
		return 2;
	}
	if (!scenario(scenario_name, design, ring, recheck)) {
		fprintf(stderr, "unknown scenario: %s\n", scenario_name);
		return 2;
	}
	return 0;
}
