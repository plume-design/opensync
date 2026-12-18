/*
Copyright (c) 2015, Plume Design Inc. All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:
   1. Redistributions of source code must retain the above copyright
      notice, this list of conditions and the following disclaimer.
   2. Redistributions in binary form must reproduce the above copyright
      notice, this list of conditions and the following disclaimer in the
      documentation and/or other materials provided with the distribution.
   3. Neither the name of the Plume Design Inc. nor the
      names of its contributors may be used to endorse or promote products
      derived from this software without specific prior written permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
DISCLAIMED. IN NO EVENT SHALL Plume Design Inc. BE LIABLE FOR ANY
DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES
(INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND
ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
(INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
*/

#include <stdlib.h>
#include <unistd.h>
#include <module.h>
#include <const.h>
#include <memutil.h>
#include <log.h>
#include <osw_module.h>
#include <osw_etc.h>
#include <osw_time.h>
#include <osw_confsync.h>
#include <ev.h>

/* Creating this file holds confsync for the configured
 * number of seconds, and creating it again extends the hold.
 * The file is removed once the hold is in place, which needs
 * confsync to be idle first. Callers wait for that before
 * they touch the radios.
 */
#define OW_CONFSYNC_POSTPONE_FILE_PATH_DEFAULT    "/tmp/owm_confsync_stunt"
#define OW_CONFSYNC_POSTPONE_FILE_SECONDS_DEFAULT "10"

struct ow_confsync_postpone_file
{
    struct osw_confsync *cs;
    struct osw_confsync_changed *csc;
    const char *path;
    uint64_t duration_nsec;
    ev_stat stat;
};

static const char *ow_confsync_postpone_file_get_path(void)
{
    return osw_etc_get("OW_CONFSYNC_POSTPONE_FILE_PATH") ?: OW_CONFSYNC_POSTPONE_FILE_PATH_DEFAULT;
}

static int ow_confsync_postpone_file_get_seconds(void)
{
    return atoi(osw_etc_get("OW_CONFSYNC_POSTPONE_FILE_SECONDS") ?: OW_CONFSYNC_POSTPONE_FILE_SECONDS_DEFAULT);
}

static void ow_confsync_postpone_file_try(struct ow_confsync_postpone_file *pf)
{
    if (access(pf->path, F_OK) != 0) return;
    if (osw_confsync_postpone(pf->cs, pf->duration_nsec) == false) return;
    unlink(pf->path);
}

static void ow_confsync_postpone_file_stat_cb(struct ev_loop *loop, ev_stat *arg, int events)
{
    struct ow_confsync_postpone_file *pf = container_of(arg, struct ow_confsync_postpone_file, stat);
    ow_confsync_postpone_file_try(pf);
}

static void ow_confsync_postpone_file_cs_changed_cb(struct osw_confsync *cs, void *priv)
{
    struct ow_confsync_postpone_file *pf = priv;
    ow_confsync_postpone_file_try(pf);
}

static void ow_confsync_postpone_file_start(struct ev_loop *loop, struct osw_confsync *cs)
{
    struct ow_confsync_postpone_file *pf = CALLOC(1, sizeof(*pf));
    const int seconds = ow_confsync_postpone_file_get_seconds();

    pf->cs = cs;
    pf->path = ow_confsync_postpone_file_get_path();
    pf->duration_nsec = OSW_TIME_SEC(seconds);
    LOGN("ow: confsync: postpone: file: path='%s' seconds=%d", pf->path, seconds);
    ev_stat_init(&pf->stat, ow_confsync_postpone_file_stat_cb, pf->path, 0);
    ev_stat_start(loop, &pf->stat);
    ev_unref(loop);

    /* The callback also runs right away, which picks up a
     * file created before OWM started.
     */
    pf->csc = osw_confsync_register_changed_fn(cs, __FILE__, ow_confsync_postpone_file_cs_changed_cb, pf);
}

OSW_MODULE(ow_confsync_postpone_file)
{
    struct ev_loop *loop = OSW_MODULE_LOAD(osw_ev);
    OSW_MODULE_LOAD(osw_confsync);
    ow_confsync_postpone_file_start(loop, osw_confsync_get());
    return NULL;
}
