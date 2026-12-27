/*
 * PS MTP Explorer - FileMerger integration
 * Original Author: nueex
 * Copyright (C) 2026 nueex
 * SPDX-License-Identifier: GPL-3.0-or-later
 * GNU GPL version 3 or later; see LICENSE and LICENSING.md.
 * WITHOUT ANY WARRANTY; see LICENSE.
 *
 * Split-file part scanning and join/merge for the local browser.
 * Detects part sets such as "game.pkg.part001", "film.mkv.001", "blob_07",
 * orders them with a natural (numeric-aware) comparison, previews the total
 * size, joins them with a fixed 4 MiB streaming buffer and verifies the
 * result against a sidecar hash file (".sha256", ".md5", "sha256sums").
 * Every step is appended to /data/merge_manager.log.
 */
#ifndef PSMTP_MERGE_H
#define PSMTP_MERGE_H
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "psmtp/copy.h"
#define PSMTP_MERGE_PATH 256
#define PSMTP_MERGE_MAX_PARTS 128
#define PSMTP_MERGE_MAX_GROUPS 16
#define PSMTP_MERGE_BUFFER (4u*1024u*1024u)
enum { PSMTP_MERGE_HASH_SHA256 = 0, PSMTP_MERGE_HASH_MD5 = 1 };
typedef struct { char name[192],path[PSMTP_MERGE_PATH]; uint64_t bytes; uint64_t index; int ordered; } psmtp_merge_part;
typedef struct {
    char base[PSMTP_MERGE_PATH],dir[PSMTP_MERGE_PATH];
    uint64_t total;
    size_t count;
    psmtp_merge_part parts[PSMTP_MERGE_MAX_PARTS];
} psmtp_merge_group;
typedef struct { psmtp_merge_group groups[PSMTP_MERGE_MAX_GROUPS]; size_t count; int truncated; } psmtp_merge_scan;
typedef struct {
    const psmtp_merge_group *group;
    char output[PSMTP_MERGE_PATH];
    int algo,has_sidecar;
    char expected[80];
    mtp_copy_progress progress;
    void *progress_user;
    int (*cancelled)(void *);
    void *cancelled_user;
    /* results */
    char digest_hex[72];
    int verified,rc_errno;
    const char *stage;
} psmtp_merge_job;
/* Scan one directory; groups are sorted by part count (largest first) and
 * parts inside each group by natural name order. Returns mtp_error. */
int psmtp_merge_find(const char *dir,psmtp_merge_scan *out,FILE *log);
/* Re-order a group's parts by ascending size instead of name. */
void psmtp_merge_order_bytes(psmtp_merge_group *g);
/* Natural (index-aware) part ordering used after scanning. */
void psmtp_merge_group_sort(psmtp_merge_group *g);
/* Parse a part suffix ("file.part001" etc.). Returns 1 when `name` looks like
 * a numbered part and fills base/index. */
int psmtp_merge_part_base(const char *name,char *base,size_t basesz,uint64_t *index);
/* Destination path "<dir>/<base>.pkg" (base keeps an existing .pkg suffix). */
int psmtp_merge_output(const psmtp_merge_group *g,char *out,size_t outsz);
/* Look for "<base>.sha256" / "<base>.md5" / "sha256sums" / "md5sums" in the
 * group directory. Returns 1 when a usable reference hash was found. */
int psmtp_merge_sidecar(const psmtp_merge_group *g,int *algo,char *hex,size_t hexsz,FILE *log);
/* Blocking join: honours cancelled()/progress() between buffers, removes the
 * partial output on error or cancel, verifies the final size and, when a
 * sidecar hash is present in the job, compares the streamed digest. */
int psmtp_merge_run(psmtp_merge_job *job,FILE *log);
/* Delete the original parts after a successful join (user confirmed). */
int psmtp_merge_cleanup(psmtp_merge_job *job,FILE *log,char *status,size_t statussz);
/* Append a timestamped line to the merge log (app + /data/merge_manager.log). */
void psmtp_merge_note(FILE *log,const char *format,...);
#endif
