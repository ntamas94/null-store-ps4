// Piece verification and disk writes on a worker thread, so hashing never stalls the network loop.
//
// The network thread owns all torrent state. It hands the worker a finished piece's buffer (which nothing else
// touches until the result is collected), the worker hashes it and writes it to the files, and the network thread
// applies the outcome in hasher_collect().
// Ported from upstream pull request #27 (nett00n) to this engine's helpers. Included by torrent.c.

typedef struct {
    uint32_t idx, len;
    const uint8_t *buf;
} hash_job;

typedef struct {
    uint32_t idx;
    int status, err;
} hash_result;

typedef struct {
    pthread_mutex_t lock;
    pthread_cond_t wake;
    pthread_t thread;
    torrent_session *session;
    torrent_t *torrent;
    hash_job *jobs;
    hash_result *results;
    int capacity, njobs, nresults;
    int outstanding; // submitted and not yet collected
    int quit;
} hasher_t;

#define HASHER ((hasher_t *)piece_hasher)

static void *hasher_thread(void *arg) {
    hasher_t *h = arg;
    session_bind(h->session);
    for (;;) {
        pthread_mutex_lock(&h->lock);
        while (!h->njobs && !h->quit)
            pthread_cond_wait(&h->wake, &h->lock);
        if (!h->njobs) {
            pthread_mutex_unlock(&h->lock);
            return NULL;
        }
        hash_job job = h->jobs[0];
        memmove(h->jobs, h->jobs + 1, (size_t)(--h->njobs) * sizeof *h->jobs);
        pthread_mutex_unlock(&h->lock);

        hash_result r = {job.idx, 0, 0};
        r.status = piece_store(h->torrent, job.idx, job.buf, job.len, &r.err);

        pthread_mutex_lock(&h->lock);
        h->results[h->nresults++] = r;
        pthread_mutex_unlock(&h->lock);
    }
}

static int hasher_start(torrent_t *t) {
    hasher_t *h = calloc(1, sizeof *h);
    if (!h)
        return -1;
    h->capacity = act_cap + 1; // one piece may be checked while act_cap others download
    h->jobs = calloc((size_t)h->capacity, sizeof *h->jobs);
    h->results = calloc((size_t)h->capacity, sizeof *h->results);
    h->session = session_current();
    h->torrent = t;
    pthread_mutex_init(&h->lock, NULL);
    pthread_cond_init(&h->wake, NULL);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 256 * 1024);
    int e = h->jobs && h->results ? pthread_create(&h->thread, &attr, hasher_thread, h) : ENOMEM;
    pthread_attr_destroy(&attr);
    if (e) {
        LOG("Piece hashing stays on the network thread: cannot start worker (" EFMT ")", EARG(e));
        free(h->jobs);
        free(h->results);
        free(h);
        return -1;
    }
    piece_hasher = h;
    return 0;
}

static int hasher_submit(torrent_t *t, int a) {
    (void)t;
    hasher_t *h = HASHER;
    if (!h)
        return 0;
    active_t *p = &act[a];
    pthread_mutex_lock(&h->lock);
    if (h->njobs >= h->capacity) {
        pthread_mutex_unlock(&h->lock);
        return 0;
    }
    h->jobs[h->njobs++] = (hash_job){p->idx, p->len, p->buf};
    h->outstanding++;
    pthread_cond_signal(&h->wake);
    pthread_mutex_unlock(&h->lock);
    p->verifying = 1;
    return 1;
}

static int hasher_pending(void) {
    hasher_t *h = HASHER;
    if (!h)
        return 0;
    pthread_mutex_lock(&h->lock);
    int n = h->outstanding;
    pthread_mutex_unlock(&h->lock);
    return n > 0;
}

static void hasher_collect(torrent_t *t, int64_t now) {
    hasher_t *h = HASHER;
    if (!h)
        return;
    for (;;) {
        pthread_mutex_lock(&h->lock);
        if (!h->nresults) {
            pthread_mutex_unlock(&h->lock);
            return;
        }
        hash_result r = h->results[0];
        memmove(h->results, h->results + 1, (size_t)(--h->nresults) * sizeof *h->results);
        h->outstanding--;
        pthread_mutex_unlock(&h->lock);
        int a = act_find(r.idx);
        if (a < 0)
            continue;
        act[a].verifying = 0;
        piece_result(t, a, r.status, r.err, now);
    }
}

static void hasher_stop(torrent_t *t, int64_t now) {
    hasher_t *h = HASHER;
    if (!h)
        return;
    pthread_mutex_lock(&h->lock);
    h->quit = 1;
    pthread_cond_broadcast(&h->wake);
    pthread_mutex_unlock(&h->lock);
    pthread_join(h->thread, NULL); // finishes the queued pieces so downloaded data is not thrown away
    hasher_collect(t, now);
    piece_hasher = NULL;
    pthread_mutex_destroy(&h->lock);
    pthread_cond_destroy(&h->wake);
    free(h->jobs);
    free(h->results);
    free(h);
}
