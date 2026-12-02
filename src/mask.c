/* k-inj: masking for error reports. Same rules as the lab's klog digest:
 *   - IPv4 addresses become IP-1, IP-2, ... (numbered in order of first appearance; 127.0.0.1 and
 *     0.0.0.0 stay),
 *   - e-mail addresses become EMAIL,
 *   - console user IDs become USER in every spelling (0x1a2b3c4d, 1a2b3c4d, 439041101, and inside
 *     /user/home/). IDs are learned from the text itself ("userId=0x...", "UserId":439041101,
 *     "of user 1a2b3c4d", /user/home/<id>) in a first pass, so an ID is hidden even where it first
 *     appears without its label.
 *
 * Copyright (C) 2026 mcboing. GPL-3.0-or-later, see LICENSE. */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "kl.h"

void kl_mask_init(kl_mask_t *m) {
    memset(m, 0, sizeof(*m));
}

static void add_id(kl_mask_t *m, unsigned long v) {
    if (v <= 0xFFFF || v >= 0xFFFFFFFFul) {
        return;   /* 0, -1 and small numbers are not user IDs */
    }
    for (int i = 0; i < m->nids; i++) {
        if (m->ids[i] == (uint32_t)v) {
            return;
        }
    }
    if (m->nids < KL_MASK_IDS) {
        m->ids[m->nids++] = (uint32_t)v;
    }
}

static bool is_hex(char c) {
    return isxdigit((unsigned char)c) != 0;
}

/* A value right after a user-ID label: 0x<hex>, 8 hex digits, or 6+ decimal digits. */
static void learn_value(kl_mask_t *m, const char *p) {
    while (*p == ' ' || *p == '=' || *p == ':' || *p == '"' || *p == '{' || *p == '[') {
        p++;
    }
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X') && is_hex(p[2])) {
        add_id(m, strtoul(p + 2, NULL, 16));
        return;
    }
    int nh = 0, nd = 0;
    bool letters = false;
    while (is_hex(p[nh])) {
        letters |= !isdigit((unsigned char)p[nh]);
        nh++;
    }
    while (isdigit((unsigned char)p[nd])) {
        nd++;
    }
    if (nh == 8 && (letters || nd == 8) && !is_hex(p[8])) {
        add_id(m, strtoul(p, NULL, 16));
    } else if (nd >= 6 && !is_hex(p[nd])) {
        add_id(m, strtoul(p, NULL, 10));
    }
}

void kl_mask_learn(kl_mask_t *m, const char *line) {
    for (const char *p = line; *p; p++) {
        if (strncasecmp(p, "userid", 6) == 0) {
            learn_value(m, p + 6);
        } else if (strncasecmp(p, "user_id", 7) == 0) {
            learn_value(m, p + 7);
        } else if (strncmp(p, "of user ", 8) == 0) {
            learn_value(m, p + 8);
        } else if (strncmp(p, "/user/home/", 11) == 0) {
            learn_value(m, p + 11);
        }
    }
}

/* ---------- masking one line ---------- */

/* An IPv4 address at p (four 0-255 parts, not part of a longer dotted number): its length, else 0. */
static size_t ip_at(const char *start, const char *p) {
    if (p > start && (isdigit((unsigned char)p[-1]) || p[-1] == '.')) {
        return 0;
    }
    const char *q = p;
    for (int part = 0; part < 4; part++) {
        int n = 0, v = 0;
        while (isdigit((unsigned char)*q) && n < 4) {
            v = v * 10 + (*q - '0');
            q++;
            n++;
        }
        if (!n || n > 3 || v > 255) {
            return 0;
        }
        if (part < 3) {
            if (*q != '.') {
                return 0;
            }
            q++;
        }
    }
    if (isdigit((unsigned char)*q) || (*q == '.' && isdigit((unsigned char)q[1]))) {
        return 0;
    }
    return (size_t)(q - p);
}

static int ip_number(kl_mask_t *m, const char *ip, size_t n) {
    for (int i = 0; i < m->nips; i++) {
        if (strlen(m->ips[i]) == n && !strncmp(m->ips[i], ip, n)) {
            return i + 1;
        }
    }
    if (m->nips < KL_MASK_IPS && n < sizeof(m->ips[0])) {
        memcpy(m->ips[m->nips], ip, n);
        m->ips[m->nips][n] = '\0';
        return ++m->nips;
    }
    return 0;
}

static bool email_char(char c) {
    return isalnum((unsigned char)c) || c == '.' || c == '_' || c == '%' || c == '+' || c == '-';
}

/* An e-mail address around the '@' at p: [*s, *e) when it is one. */
static bool email_at(const char *start, const char *p, const char **s, const char **e) {
    const char *a = p;
    while (a > start && email_char(a[-1])) {
        a--;
    }
    const char *b = p + 1;
    while (isalnum((unsigned char)*b) || *b == '.' || *b == '-') {
        b++;
    }
    while (b > p + 1 && b[-1] == '.') {   /* a full stop after the address is not part of it */
        b--;
    }
    const char *dot = NULL;
    for (const char *q = p + 1; q < b; q++) {
        if (*q == '.') {
            dot = q;
        }
    }
    if (a == p || !dot || b - dot < 3) {
        return false;
    }
    *s = a;
    *e = b;
    return true;
}

/* A known user ID spelled at p (with word boundaries): its length, else 0. */
static size_t id_at(const kl_mask_t *m, const char *start, const char *p) {
    if (p > start && isalnum((unsigned char)p[-1])) {
        return 0;
    }
    for (int i = 0; i < m->nids; i++) {
        char forms[3][24];
        snprintf(forms[0], sizeof(forms[0]), "0x%08x", m->ids[i]);
        snprintf(forms[1], sizeof(forms[1]), "%08x", m->ids[i]);
        snprintf(forms[2], sizeof(forms[2]), "%u", m->ids[i]);
        for (int f = 0; f < 3; f++) {
            size_t n = strlen(forms[f]);
            if (!strncasecmp(p, forms[f], n) && !isalnum((unsigned char)p[n])) {
                return n;
            }
        }
    }
    return 0;
}

void kl_mask_line(kl_mask_t *m, const char *in, char *out, size_t cap) {
    size_t o = 0;
    for (const char *p = in; *p && o + 1 < cap;) {
        const char *rep = NULL;
        char tmp[16];
        size_t skip = 0, n;
        const char *es, *ee;
        if (isdigit((unsigned char)*p) && (n = ip_at(in, p))) {
            if ((n == 9 && !strncmp(p, "127.0.0.1", 9)) || (n == 7 && !strncmp(p, "0.0.0.0", 7))) {
                rep = NULL;
            } else {
                snprintf(tmp, sizeof(tmp), "IP-%d", ip_number(m, p, n));
                rep = tmp;
                skip = n;
            }
        }
        if (!rep && (n = id_at(m, in, p))) {
            rep = "USER";
            skip = n;
        }
        if (!rep && *p == '@' && email_at(in, p, &es, &ee)) {
            /* the local part is already copied: take it back */
            size_t back = (size_t)(p - es);
            o = o >= back ? o - back : 0;
            rep = "EMAIL";
            skip = (size_t)(ee - p);
        }
        if (rep) {
            size_t rl = strlen(rep);
            if (o + rl + 1 >= cap) {
                break;
            }
            memcpy(out + o, rep, rl);
            o += rl;
            p += skip;
            continue;
        }
        out[o++] = *p++;
    }
    out[o] = '\0';
}

/* Learns user IDs from a whole file (call for every file of a report before masking any). */
int kl_mask_learn_file(kl_mask_t *m, const char *path) {
    FILE *f = fopen(path, "r");
    char *line = malloc(16384);
    if (!f || !line) {
        if (f) {
            fclose(f);
        }
        free(line);
        return -1;
    }
    while (fgets(line, 16384, f)) {
        kl_mask_learn(m, line);
    }
    fclose(f);
    free(line);
    return 0;
}

/* Masks a file in place with what m knows. 0 ok, -1 error (the file is left as it was). */
int kl_mask_apply_file(kl_mask_t *m, const char *path) {
    FILE *f = fopen(path, "r");
    char *line = malloc(16384), *out = malloc(16384 + 256);
    char tmp[PATH_MAX];
    snprintf(tmp, sizeof(tmp), "%s.masking", path);
    FILE *w = f ? fopen(tmp, "w") : NULL;
    int rc = (f && w && line && out) ? 0 : -1;
    while (rc == 0 && fgets(line, 16384, f)) {
        kl_mask_line(m, line, out, 16384 + 256);
        if (fputs(out, w) == EOF) {
            rc = -1;
        }
    }
    if (f) {
        fclose(f);
    }
    if (w && fclose(w) != 0) {
        rc = -1;
    }
    free(line);
    free(out);
    if (rc == 0 && rename(tmp, path) != 0) {
        rc = -1;
    }
    if (rc != 0) {
        unlink(tmp);
    }
    return rc;
}
