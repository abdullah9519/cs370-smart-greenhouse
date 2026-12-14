/* hub_conn.c - per-connection packet checks. Pure: no system calls, no
 * logging (the caller logs with the context it has). See hub.h. */
#include "hub.h"

#include <string.h>

void hub_conn_reset(struct hub_conn *c)
{
    memset(c, 0, sizeof *c);
    c->fd = -1;
    c->sensor = -1;
}

void hub_conn_open(struct hub_conn *c, int fd, pid_t pid, uint64_t now_mono_ns)
{
    hub_conn_reset(c);
    c->fd = fd;
    c->pid = pid;
    c->opened_mono_ns = now_mono_ns;
}

int hub_conn_packet(struct hub_conn *c, struct hub_counters *k, const uint8_t *buf, size_t len,
                    struct gh_msg *out, struct hub_pkt_info *pi)
{
    memset(pi, 0, sizeof *pi);
    /* gh_msg_decode checks len == 64 before reading buf, so a longer real
     * length (recv with MSG_TRUNC) never reads past the caller's buffer. */
    int rc = gh_msg_decode(buf, len, out);
    if (rc != 0) {
        pi->decode_rc = rc;
        unsigned idx = (unsigned)-rc;
        if (idx >= GH_MSG_E_COUNT) /* cannot happen; keep the index in range */
            idx = 0;
        c->decode_errors++;
        if (c->sensor >= 0) {
            k->s[c->sensor].decode_errors++;
            k->s[c->sensor].decode_err[idx]++;
        } else {
            k->unidentified_decode_errors++;
            k->unidentified_decode_err[idx]++;
        }
        return HUB_PKT_BAD;
    }
    if (c->sensor < 0) {
        c->sensor = (int)out->sensor_id;
        pi->first = 1;
        k->s[c->sensor].connections++;
    } else if ((int)out->sensor_id != c->sensor) {
        pi->wrong_sensor = (int)out->sensor_id;
        k->s[c->sensor].protocol_errors++;
        return HUB_PKT_PROTO;
    }
    struct hub_sensor_counters *sc = &k->s[c->sensor];
    if (c->have_seq) {
        if (out->seq > c->next_seq) {
            /* Within one connection (one worker process) a gap can only be
             * transport loss: the worker's queue overflowed. */
            pi->gap = out->seq - c->next_seq;
            c->gaps++;
            c->lost += pi->gap;
            sc->seq_gaps++;
            sc->records_lost += pi->gap;
        } else if (out->seq < c->next_seq) {
            pi->regress = 1;
            c->regress++;
            sc->seq_regress++;
        }
    }
    c->have_seq = 1;
    c->next_seq = out->seq + 1;
    c->records++;
    sc->records++;
    return HUB_PKT_VALID;
}
