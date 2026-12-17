/*
 * SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifdef __linux__
#define _GNU_SOURCE
#endif

#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef __linux__
#include <dirent.h>
#include <limits.h>
#endif

#include "adios2/common/ADIOSConfig.h"
#include <atl.h>
#include <evpath.h>

#include <SSTConfig.h>

#include <pthread.h>

#include <rdma/fabric.h>
#include <rdma/fi_cm.h>
#include <rdma/fi_domain.h>
#include <rdma/fi_endpoint.h>
#include <rdma/fi_rma.h>

#ifdef SST_HAVE_CRAY_CXI
#include <stdbool.h>
// This comment prevents clang-format from reordering these includes.
// The CXI extension header requires the bool header, but does not include it on its own.
#include <rdma/fi_cxi_ext.h>
#endif

#if defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define NO_SANITIZE_THREAD __attribute__((no_sanitize("thread")))
#endif
#endif

#ifndef NO_SANITIZE_THREAD
#define NO_SANITIZE_THREAD
#endif

#ifdef SST_HAVE_FI_GNI
#include <rdma/fi_ext_gni.h>
#ifdef SST_HAVE_CRAY_DRC
#include <rdmacred.h>

#define DP_DRC_MAX_TRY 60
#define DP_DRC_WAIT_USEC 1000000

#endif /* SST_HAVE_CRAY_DRC */
#endif /* SST_HAVE_FI_GNI */

#include "sst_data.h"

#include "dp_interface.h"

#define DP_AV_DEF_SIZE 512
#define REQ_LIST_GRAN 8
#define DP_DATA_RECV_SIZE 64
#define DP_PENDING_READ_LIMIT 1024

static pthread_mutex_t fabric_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t wsr_mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_mutex_t ts_mutex = PTHREAD_MUTEX_INITIALIZER;

/*
 * Internal version of deprecated APIs.
 * These are used internally to avoid compiler warnings.
 */

#define ADIOS_FI_MR_BASIC (1 << 0)
#define ADIOS_FI_LOCAL_MR (1ULL << 55)

/*
 * Wrapper for fi_mr_reg() with additional parameters endpoint and mr_mode.
 * If mr_mode includes FI_MR_ENDPOINT, the memory region must be bound to the
 * endpoint and enabled before use.
 */
int sst_fi_mr_reg(
    /* first two parameters for verbose logging */
    CP_Services Svcs, void *CP_Stream,
    /* regular fi_mir_reg() parameters*/
    struct fid_domain *domain, const void *buf, size_t len, uint64_t acs, uint64_t offset,
    uint64_t requested_key, uint64_t flags, struct fid_mr **mr, void *context,
    /* additional parameters for binding the mr to the endpoint*/
    struct fid_ep *endpoint, int mr_mode)
{
    *mr = NULL;
    int res = fi_mr_reg(domain, buf, len, acs, offset, requested_key, flags, mr, context);
    int is_mr_endpoint = (mr_mode & FI_MR_ENDPOINT) != 0;
    if (res != FI_SUCCESS || !*mr)
    {
        Svcs->verbose(CP_Stream, DPCriticalVerbose,
                      "fi_mr_reg failed with %il (%s). A possible cause is that some providers do "
                      "not support automated key provisioning, but ADIOS2 currently requires it.\n",
                      res, fi_strerror(res));
        return res;
    }
    if (!is_mr_endpoint)
    {
        return res;
    }

    /*
     * When the domain_attr->mr_mode includes FI_MR_ENDPOINT, the memory region
     * needs to be bound to the endpoint and explicitly enabled after that.
     */
    res = fi_mr_bind(*mr, &endpoint->fid, 0);
    if (res != FI_SUCCESS)
    {
        Svcs->verbose(CP_Stream, DPCriticalVerbose, "fi_mr_bind failed with %ul (%s)\n", res,
                      fi_strerror(res));
        return res;
    }
    res = fi_mr_enable(*mr);
    if (res != FI_SUCCESS)
    {
        Svcs->verbose(CP_Stream, DPCriticalVerbose, "fi_mr_enable failed with %ul (%s)\n", res,
                      fi_strerror(res));
        return res;
    }
    return res;
}

/*
 * Simple wrapper to create a log entry upon failing fi_*() function calls.
 */
int guard_fi_return(int code, CP_Services Svcs, CManager cm, char const *msg)
{
    if (code != FI_SUCCESS)
    {
        Svcs->verbose(cm, DPCriticalVerbose, "%s: %s (%lu)\n", msg, fi_strerror(code), code);
    }
    return code;
}

// Linked list of events that were retrieved by the progress thread
// and that can be requested by the main thread
struct cq_event_list
{
    struct fi_cq_data_entry *value;
    // possibly null
    // if not a single item is emplaced, then cq_manual_progress.cq_event_list is null
    struct cq_event_list *next;
};

// Parameters for make_progress(), launched either as a separate thread
// to make manual progress in fabrics that require it, or used to make manual
// progress synchronously on the main thread in readers.
struct cq_manual_progress
{
    struct fid_cq *cq_signal;

    struct cq_event_list *cq_event_list;
    // for thread-safe concurrent access (1 writer 1 reader)
    pthread_mutex_t cq_event_list_mutex;
    // are there any events currently in the list?
    char cq_event_list_filled;
    // signal is sent when an item is enplaced
    pthread_cond_t cq_even_list_signal;

    CP_Services Svcs;
    void *Stream;
    // main thread sets this to 0 for telling the thread to come home again
    int do_continue;
};

// called by progress thread
void cq_manual_progress_push(struct cq_manual_progress *self, struct cq_event_list *item)
{
    pthread_mutex_lock(&self->cq_event_list_mutex);
    if (!self->cq_event_list)
    {
        self->cq_event_list = item;
    }
    else
    {
        struct cq_event_list *head = self->cq_event_list;
        while (head->next)
        {
            head = head->next;
        }
        head->next = item;
    }
    self->cq_event_list_filled = 1;
    pthread_mutex_unlock(&self->cq_event_list_mutex);
    pthread_cond_signal(&self->cq_even_list_signal);
}

// called by main thread
// will block until data becomes available
struct fi_cq_data_entry *cq_manual_progress_pop(struct cq_manual_progress *self)
{
    struct fi_cq_data_entry *res;
    pthread_mutex_lock(&self->cq_event_list_mutex);
    while (!self->cq_event_list_filled)
    {
        pthread_cond_wait(&self->cq_even_list_signal, &self->cq_event_list_mutex);
    }
    assert(self->cq_event_list);
    struct cq_event_list *head = self->cq_event_list;
    res = head->value;
    self->cq_event_list = head->next;
    self->cq_event_list_filled = self->cq_event_list ? 1 : 0;
    pthread_mutex_unlock(&self->cq_event_list_mutex);
    free(head);
    return res;
}

static void make_some_progress(struct cq_manual_progress *params, int timeout,
                               struct fi_cq_data_entry *CQEntries, size_t batch_size)
{
    struct fi_cq_data_entry data_entry;
    params->Svcs->verbose(params->Stream, DPTraceVerbose, "in make_some_progress\n");
    if (!CQEntries || batch_size == 0)
    {
        // use stack-allocated "buffer"
        CQEntries = &data_entry;
        batch_size = 1;
    }
    params->Svcs->verbose(params->Stream, DPTraceVerbose, "blocking on CQ read, batch size %d\n",
                          batch_size);
    ssize_t rc = fi_cq_sread(params->cq_signal, (void *)CQEntries, batch_size, NULL, timeout);
    params->Svcs->verbose(params->Stream, DPTraceVerbose,
                          "Done with fi_cq_sread(), do_continue is %d\n", params->do_continue);
    if (rc < 1)
    {
        params->Svcs->verbose(params->Stream, DPTraceVerbose, "Trying fi_cq_readerr\n");
        struct fi_cq_err_entry error = {.err = 0};
        fi_cq_readerr(params->cq_signal, &error, 0);
        if (error.err != -FI_SUCCESS)
        {
            params->Svcs->verbose(
                params->Stream, DPCriticalVerbose,
                "[PullSelection] no completion event (%d (%s - %s)).\n", rc, fi_strerror(error.err),
                fi_cq_strerror(params->cq_signal, error.err, error.err_data, NULL, error.len));
        }
    }
    else
    {
        params->Svcs->verbose(params->Stream, DPTraceVerbose, "Got %d cq entries\n", rc);
        for (size_t i = 0; i < rc; ++i)
        {
            struct cq_event_list *next_item = malloc(sizeof(struct cq_event_list));
            struct fi_cq_data_entry *value = malloc(sizeof(struct fi_cq_data_entry));
            memcpy(value, &CQEntries[i], sizeof(struct fi_cq_data_entry));
            next_item->value = value;
            next_item->next = NULL;
            params->Svcs->verbose(params->Stream, DPTraceVerbose, "manual progress push %d\n", i);
            cq_manual_progress_push(params, next_item);
        }
    }
}

static void *make_progress(void *params_)
{
    struct cq_manual_progress *params = (struct cq_manual_progress *)params_;
    size_t const batch_size = 100;
    struct fi_cq_data_entry CQEntries[batch_size];

    params->Svcs->verbose(params->Stream, DPTraceVerbose, "make_progress thread started\n");
    while (params->do_continue)
    {
        /*
         * The main purpose of this worker thread is to make repeated blocking calls to the blocking
         * fi_cq_sread(). Some providers don't make progress in a timely fashion otherwise (e.g.
         * shm).
         */
        make_some_progress(params, 100, CQEntries, batch_size);
    }
    params->Svcs->verbose(params->Stream, DPSummaryVerbose, "make_progress thread exiting\n");
    return NULL;
}

static int global_fabric_refcount = 0;
static struct fid_fabric *global_fabric = NULL;

struct fabric_state
{
    struct fi_context *ctx;
    // struct fi_context *lctx;
    struct fi_info *info;
    // struct fi_info *linfo;
    int local_mr_req;
    int mr_virt_addr; /* Stores if the mr_mode includes FI_MR_VIRT_ADDR */
    int rx_cq_data;
    size_t addr_len;
    size_t msg_prefix_size;
    struct fid_fabric *fabric;
    struct fid_domain *domain;
    struct fid_ep *signal;
    struct fid_cq *cq_signal;
    struct fid_av *av;
    pthread_t listener;
#ifdef SST_HAVE_CRAY_CXI
    struct cxi_auth_key *cxi_auth_key;
#endif
#ifdef SST_HAVE_CRAY_DRC
    drc_info_handle_t drc_info;
    uint32_t credential;
    struct fi_gni_auth_key *auth_key;
#endif /* SST_HAVE_CRAY_DRC */
    struct cq_manual_progress *cq_manual_progress;
    pthread_t pthread_id;
};

// Wrapper for fi_cq_sread to be called in its stead from the main thread.
// If a progress thread is running, then we wait for data to become available there.
// Otherwise fi_cq_sread() is called synchronously.
void cq_read(struct fabric_state *fabric, struct fi_cq_data_entry *CQEntry, CP_Services Svcs,
             void *Stream)
{
    if (fabric->cq_manual_progress)
    {
        if (fabric->pthread_id == 0)
        {
            // We're on the reader side. No progress thread was launched, but
            // the fabric demands manual progress.
            // We cannot directly call fi_cq_sread() now since it might have
            // been called before at other places. There might be results
            // in the queue.
            if (!fabric->cq_manual_progress->cq_event_list_filled)
            {
                make_some_progress(fabric->cq_manual_progress, -1, NULL, 0);
                if (!fabric->cq_manual_progress->cq_event_list_filled)
                {
                    Svcs->verbose(Stream, DPCriticalVerbose, "[cq_read] no completion event.");
                }
            }
        }
        struct fi_cq_data_entry *res = cq_manual_progress_pop(fabric->cq_manual_progress);
        memcpy(CQEntry, res, sizeof(struct fi_cq_data_entry));
        free(res);
    }
    else
    {
        ssize_t rc = fi_cq_sread(fabric->cq_signal, (void *)CQEntry, 1, NULL, -1);
        if (rc < 1)
        {
            struct fi_cq_err_entry error = {.err = 0};
            fi_cq_readerr(fabric->cq_signal, &error, 0);
            if (error.err != -FI_SUCCESS)
            {
                Svcs->verbose(
                    Stream, DPCriticalVerbose, "[cq_read] no completion event (%d (%s - %s)).\n",
                    rc, fi_strerror(error.err),
                    fi_cq_strerror(fabric->cq_signal, error.err, error.err_data, NULL, error.len));
            }
        }
    }
}

/*
 *  Some conventions:
 *    `RS` indicates a reader-side item.
 *    `WS` indicates a writer-side item.
 *    `WSR` indicates a writer-side per-reader item.
 *
 *   We keep different "stream" structures for the reader side and for the
 *   writer side.  On the writer side, there's actually a "stream"
 *   per-connected-reader (a WSR_Stream), with the idea that some (many?)
 *   RDMA transports will require connections/pairing, so we'd need to track
 *   resources per reader.
 *
 *   Generally the 'contact information' we exchange at init time includes
 *   the address of the local 'stream' data structure.  This address isn't
 *   particularly useful to the far side, but it can be returned with
 *   requests to indicate what resource is targeted.  For example, when a
 *   remote memory read request arrives at the writer from the reader, it
 *   includes the WSR_Stream value that is the address of the writer-side
 *   per-reader data structure.  Upon message arrival, we just cast that
 *   value back into a pointer.
 *
 *   By design, neither the data plane nor the control plane reference the
 *   other's symbols directly.  The interface between the control plane and
 *   the data plane is represented by the types and structures defined in
 *   dp_interface.h and is a set of function pointers and FFS-style
 *   descriptions of the data structures to be communicated at init time.
 *   This allows for the future possibility of loading planes at run-time, etc.
 *
 *   This "Rdma" data plane uses control plane functionality to implement
 *   the ReadRemoteMemory functionality.  That is, it both the request to
 *   read memory and the response which carries the data are actually
 *   accomplished using the connections and message delivery facilities of
 *   the control plane, made available here via CP_Services.  A real data
 *   plane would replace one or both of these with RDMA functionality.
 */

static char const *get_preferred_domain(struct _SstParams *Params)
{
    if (Params->DataInterface)
    {
        return Params->DataInterface;
    }
    else
    {
        return getenv("FABRIC_IFACE");
    }
}

#ifdef __linux__
#define MAX_NUMA_NICS 16
#define MAX_NIC_NAME 64
static char numa_local_domain[MAX_NIC_NAME];

static int in_comma_list(char const *list, char const *name)
{
    size_t len = strlen(name);
    while (list)
    {
        if (strncmp(list, name, len) == 0 && (list[len] == ',' || list[len] == '\0'))
        {
            return 1;
        }
        list = strchr(list, ',');
        if (list)
        {
            list++;
        }
    }
    return 0;
}

static int compare_nic_names(const void *a, const void *b) { return strcmp(a, b); }

/*
 * Pick a Slingshot (cxi) NIC in the NUMA domain of the first CPU this process may run on.  When
 * several NICs share the domain, spread processes over them by node-local rank.  Leaves
 * numa_local_domain empty if no NIC is found.
 */
static void find_numa_local_domain(void)
{
    char names[MAX_NUMA_NICS][MAX_NIC_NAME];
    char path[PATH_MAX];
    char const *slingshot_devices = getenv("SLINGSHOT_DEVICES");
    char const *rank_vars[] = {"PALS_LOCAL_RANKID", "SLURM_LOCALID", "OMPI_COMM_WORLD_LOCAL_RANK",
                               "MPI_LOCALRANKID"};
    cpu_set_t mask;
    struct dirent *ent;
    DIR *dir;
    int cpu, node = -1, count = 0, local_rank = 0;

    if (sched_getaffinity(0, sizeof(mask), &mask) != 0)
    {
        return;
    }
    for (cpu = 0; cpu < CPU_SETSIZE && !CPU_ISSET(cpu, &mask); cpu++)
        ;
    if (cpu == CPU_SETSIZE)
    {
        return;
    }
    snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d", cpu);
    if (!(dir = opendir(path)))
    {
        return;
    }
    while ((ent = readdir(dir)) && (sscanf(ent->d_name, "node%d", &node) != 1))
        ;
    closedir(dir);
    if (!ent)
    {
        return;
    }

    if (!(dir = opendir("/sys/class/cxi")))
    {
        return;
    }
    while ((ent = readdir(dir)) && count < MAX_NUMA_NICS)
    {
        int nic_node = -1;
        FILE *f;
        if (ent->d_name[0] == '.' || strlen(ent->d_name) >= MAX_NIC_NAME)
        {
            continue;
        }
        /* A device is usable only if the job was given it. */
        if (slingshot_devices && !in_comma_list(slingshot_devices, ent->d_name))
        {
            continue;
        }
        snprintf(path, sizeof(path), "/sys/class/cxi/%s/device/numa_node", ent->d_name);
        if ((f = fopen(path, "r")))
        {
            if (fscanf(f, "%d", &nic_node) == 1 && nic_node == node)
            {
                strcpy(names[count++], ent->d_name);
            }
            fclose(f);
        }
    }
    closedir(dir);
    if (count == 0)
    {
        return;
    }

    qsort(names, count, MAX_NIC_NAME, compare_nic_names);
    for (size_t i = 0; i < sizeof(rank_vars) / sizeof(rank_vars[0]); i++)
    {
        char const *value = getenv(rank_vars[i]);
        if (value)
        {
            local_rank = atoi(value);
            break;
        }
    }
    if (local_rank < 0)
    {
        local_rank = 0;
    }
    strcpy(numa_local_domain, names[local_rank % count]);
}

/*
 * Default NIC when neither DataInterface nor FABRIC_IFACE is set: one in this process's NUMA
 * domain, or NULL if none is found.
 */
static char const *get_numa_local_domain(void)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, find_numa_local_domain);
    return numa_local_domain[0] ? numa_local_domain : NULL;
}
#else
static char const *get_numa_local_domain(void) { return NULL; }
#endif

static void init_fabric(struct fabric_state *fabric, struct _SstParams *Params, CP_Services Svcs,
                        void *CP_Stream, char const *ifname)
{
    struct fi_info *hints, *info, *originfo, *useinfo;
    struct fi_av_attr av_attr = {FI_AV_UNSPEC};
    struct fi_cq_attr cq_attr = {0};
    int result;

    hints = fi_allocinfo();
    hints->caps =
        FI_MSG | FI_SEND | FI_RECV | FI_REMOTE_READ | FI_REMOTE_WRITE | FI_RMA | FI_READ | FI_WRITE;
    hints->mode =
        FI_CONTEXT | ADIOS_FI_LOCAL_MR | FI_CONTEXT2 | FI_MSG_PREFIX | FI_ASYNC_IOV | FI_RX_CQ_DATA;
    hints->ep_attr->type = FI_EP_RDM;
    hints->domain_attr->threading = FI_THREAD_SAFE;

    uint32_t fi_version;
#ifdef SST_HAVE_CRAY_CXI
    if (fabric->cxi_auth_key)
    {
        fi_version = FI_VERSION(1, 11);

        hints->domain_attr->mr_mode = FI_MR_ENDPOINT;
        hints->domain_attr->control_progress = FI_PROGRESS_MANUAL;
        // data progress unspecified, both are fine
        // hints->domain_attr->data_progress = FI_PROGRESS_MANUAL;

        // Authentication is needed
        // TODO: the first ID in SLINGSHOT_SVC_IDS is chosen, but we should
        // rather choose the one corresponding with the FABRIC_IFACE
        // example:
        // SLINGSHOT_SVC_IDS=5,5,5,5
        // SLINGSHOT_VNIS=1310,1271
        // SLINGSHOT_DEVICES=cxi0,cxi1,cxi2,cxi3
        // FABRIC_IFACE=cxi2 (user specified)

        hints->ep_attr->auth_key = malloc(sizeof(struct cxi_auth_key));
        memcpy(hints->ep_attr->auth_key, fabric->cxi_auth_key, sizeof(struct cxi_auth_key));
        hints->ep_attr->auth_key_size = sizeof(struct cxi_auth_key);

        hints->domain_attr->auth_key = malloc(sizeof(struct cxi_auth_key));
        memcpy(hints->domain_attr->auth_key, fabric->cxi_auth_key, sizeof(struct cxi_auth_key));
        hints->domain_attr->auth_key_size = sizeof(struct cxi_auth_key);
    }
    else
    {
        fi_version = FI_VERSION(1, 5);

        hints->domain_attr->mr_mode =
            FI_MR_VIRT_ADDR | FI_MR_ALLOCATED | FI_MR_PROV_KEY | FI_MR_LOCAL;
        hints->domain_attr->control_progress = FI_PROGRESS_AUTO;
        // data progress unspecified, both are fine
        // hints->domain_attr->data_progress = FI_PROGRESS_AUTO;
    }
#else
    fi_version = FI_VERSION(1, 5);

    // These flags are the same as required by FI_MR_BASIC, but unlike basic
    // registration, providers are not forced to keep those flags when they
    // think that not using the flags is better.
    // The RDMA DP is able to deal with this appropriately, and does so right
    // before calling fi_fabric() further below in this function.
    // So, we specify these flags instead of FI_MR_BASIC in order to leave the
    // decision up to the providers.
    hints->domain_attr->mr_mode = FI_MR_VIRT_ADDR | FI_MR_ALLOCATED | FI_MR_PROV_KEY | FI_MR_LOCAL;
    hints->domain_attr->control_progress = FI_PROGRESS_AUTO;
    // data progress unspecified, both are fine
    // hints->domain_attr->data_progress = FI_PROGRESS_AUTO;
#endif

    /*
     * ifname is passed as a function parameter of init_fabric() if
     * a provider-specific key was configured and sent to the reader.
     * Since the key is generally domain-specific, we must use that one in this
     * case.
     * The preferred domain is already considered upon key configuration,
     * so this is fine.
     */
    if (!ifname)
    {
        ifname = get_preferred_domain(Params);
    }
    if (!ifname)
    {
        ifname = get_numa_local_domain();
    }

    fabric->info = NULL;

    char const *provider_name = NULL;
    if ((provider_name = getenv("FABRIC_PROVIDER")))
    {
        size_t len = strlen(provider_name);
        hints->fabric_attr->prov_name = malloc(len + 1);
        memcpy(hints->fabric_attr->prov_name, provider_name, len + 1);
    }

    pthread_mutex_lock(&fabric_mutex);
    result = fi_getinfo(fi_version, NULL, NULL, 0, hints, &info);
    if (result != FI_SUCCESS)
    {
        Svcs->verbose(CP_Stream, DPCriticalVerbose, "opening fi_getinfo() failed with %d (%s).\n",
                      result, fi_strerror(result));
    }
    pthread_mutex_unlock(&fabric_mutex);
    if (!info)
    {
        Svcs->verbose(CP_Stream, DPCriticalVerbose, "no fabrics detected.\n");
        fabric->info = NULL;
        return;
    }
    fi_freeinfo(hints);

    originfo = info;
    useinfo = NULL;
    while (info)
    {
        char *prov_name = info->fabric_attr->prov_name;
        char *domain_name = info->domain_attr->name;

        if (ifname && strcmp(ifname, domain_name) == 0)
        {
            Svcs->verbose(CP_Stream, DPTraceVerbose, "using interface set by FABRIC_IFACE.\n");
            useinfo = info;
            break;
        }
        if ((((strcmp(prov_name, "verbs") == 0) && info->src_addr) ||
             (strcmp(prov_name, "gni") == 0) || (strcmp(prov_name, "psm2") == 0) ||
             (strcmp(prov_name, "cxi") == 0)) &&
            (!useinfo || !ifname || (strcmp(useinfo->domain_attr->name, ifname) != 0)))
        {
            Svcs->verbose(CP_Stream, DPTraceVerbose,
                          "seeing candidate fabric %s, will use this unless we "
                          "see something better.\n",
                          prov_name);
            useinfo = info;
        }
        else if (((strstr(prov_name, "verbs") && info->src_addr) || strstr(prov_name, "gni") ||
                  strstr(prov_name, "psm2") || strstr(prov_name, "cxi")) &&
                 !useinfo)
        {
            Svcs->verbose(CP_Stream, DPTraceVerbose,
                          "seeing candidate fabric %s, will use this unless we "
                          "see something better.\n",
                          prov_name);
            useinfo = info;
        }
        else
        {
            Svcs->verbose(CP_Stream, DPTraceVerbose,
                          "ignoring fabric %s because it's not of a supported type. It "
                          "may work to force this fabric to be used by setting "
                          "FABRIC_IFACE to %s, but it may not be stable or performant.\n",
                          prov_name, domain_name);
        }
        info = info->next;
    }

    info = useinfo;

    if (!info)
    {
        Svcs->verbose(CP_Stream, DPCriticalVerbose,
                      "none of the usable system fabrics are supported high speed "
                      "interfaces (verbs, gni, psm2.) To use a compatible fabric that is "
                      "being ignored (probably sockets), set the environment variable "
                      "FABRIC_IFACE to the interface name. Check the output of fi_info "
                      "to troubleshoot this message.\n");
        fabric->info = NULL;
        return;
    }
    Svcs->verbose(CP_Stream, DPPerRankVerbose, "using provider %s, domain %s.\n",
                  info->fabric_attr->prov_name, info->domain_attr->name);

    if (info->mode & FI_CONTEXT2)
    {
        fabric->ctx = calloc(2, sizeof(*fabric->ctx));
    }
    else if (info->mode & FI_CONTEXT)
    {
        fabric->ctx = calloc(1, sizeof(*fabric->ctx));
    }
    else
    {
        fabric->ctx = NULL;
    }

    if (info->mode & ADIOS_FI_LOCAL_MR)
    {
        fabric->local_mr_req = 1;
    }
    else
    {
        fabric->local_mr_req = 0;
    }

    if (info->mode & FI_MSG_PREFIX)
    {
        fabric->msg_prefix_size = info->ep_attr->msg_prefix_size;
    }
    else
    {
        fabric->msg_prefix_size = 0;
    }

    if (info->mode & FI_RX_CQ_DATA)
    {
        fabric->rx_cq_data = 1;
    }
    else
    {
        fabric->rx_cq_data = 0;
    }

    fabric->addr_len = info->src_addrlen;

    /*
     * The libfabric data-plane of SST was originally programmed to use
     * FI_MR_BASIC as mr_mode, which is equivalent to
     * FI_MR_VIRT_ADDR | FI_MR_ALLOCATED | FI_MR_PROV_KEY | FI_MR_LOCAL.
     *
     * However, HPE's CXI provider requires two changes to that:
     * (1) It does not support FI_MR_VIRT_ADDR.
     * (2) It requires use of FI_MR_ENDPOINT.
     *
     * So we propagate the bit value currently contained in the mr_mode
     * for these flags.
     */
    if (info->domain_attr->mr_mode != ADIOS_FI_MR_BASIC)
    {
        info->domain_attr->mr_mode = FI_MR_ALLOCATED | FI_MR_PROV_KEY | FI_MR_LOCAL |
                                     (FI_MR_ENDPOINT & info->domain_attr->mr_mode) |
                                     (FI_MR_VIRT_ADDR & info->domain_attr->mr_mode);
        fabric->mr_virt_addr = info->domain_attr->mr_mode & FI_MR_VIRT_ADDR ? 1 : 0;
    }
    else
    {
        fabric->mr_virt_addr = 1;
    }

#ifdef SST_HAVE_CRAY_DRC
    if (strstr(info->fabric_attr->prov_name, "gni") && fabric->auth_key)
    {
        info->domain_attr->auth_key = (uint8_t *)fabric->auth_key;
        info->domain_attr->auth_key_size = sizeof(struct fi_gni_raw_auth_key);
    }
#endif /* SST_HAVE_CRAY_DRC */
    fabric->info = fi_dupinfo(info);
    if (!fabric->info)
    {
        Svcs->verbose(CP_Stream, DPCriticalVerbose, "copying the fabric info failed.\n");
        return;
    }
    Svcs->verbose(CP_Stream, DPTraceVerbose,
                  "Fabric parameters to use at fabric initialization: %s\n",
                  fi_tostr(fabric->info, FI_TYPE_INFO));

    pthread_mutex_lock(&fabric_mutex);
    if (global_fabric_refcount == 0)
    {
        Svcs->verbose(CP_Stream, DPSummaryVerbose, "opening fabric with provider %s\n",
                      info->fabric_attr->prov_name);
        result = fi_fabric(info->fabric_attr, &fabric->fabric, fabric->ctx);
        if (result != FI_SUCCESS)
        {
            Svcs->verbose(CP_Stream, DPCriticalVerbose,
                          "opening fabric access failed with %d (%s). This is fatal.\n", result,
                          fi_strerror(result));
            return;
        }
        global_fabric_refcount = 1;
        global_fabric = fabric->fabric;
    }
    else
    {
        Svcs->verbose(CP_Stream, DPSummaryVerbose, "Reusing open fabric with provider %s\n",
                      info->fabric_attr->prov_name);
        fabric->fabric = global_fabric;
        global_fabric_refcount++;
    }
    pthread_mutex_unlock(&fabric_mutex);

    result = fi_domain(fabric->fabric, info, &fabric->domain, fabric->ctx);
    if (result != FI_SUCCESS)
    {
        Svcs->verbose(CP_Stream, DPCriticalVerbose,
                      "accessing domain failed with %d (%s). This is fatal.\n", result,
                      fi_strerror(result));
        fprintf(stderr, "SST RDMA Dataplane failure.  fi_domain() has failed, which may "
                        "mean that libfabric is defaulting to the wrong interface.  Check "
                        "your FABRIC_IFACE environment variable (or specify one).\n");
        return;
    }
    info->ep_attr->type = FI_EP_RDM;
    result = fi_endpoint(fabric->domain, info, &fabric->signal, fabric->ctx);
    if (result != FI_SUCCESS || !fabric->signal)
    {
        Svcs->verbose(CP_Stream, DPCriticalVerbose,
                      "opening endpoint failed with %d (%s). This is fatal.\n", result,
                      fi_strerror(result));
        return;
    }

    av_attr.type = FI_AV_MAP;
    // The shm provider crashes in fi_cq_read() if specifying
    // a count larger than 256 here.
    // As this an optimization flag only, it seems safer to skip it here.
    if (strncmp(fabric->info->fabric_attr->prov_name, "shm", 4) != 0)
    {
        av_attr.count = DP_AV_DEF_SIZE;
    }
    av_attr.ep_per_node = 0;
    result = fi_av_open(fabric->domain, &av_attr, &fabric->av, fabric->ctx);
    if (result != FI_SUCCESS)
    {
        Svcs->verbose(CP_Stream, DPCriticalVerbose,
                      "could not initialize address vector, failed with %d "
                      "(%s). This is fatal.\n",
                      result, fi_strerror(result));
        return;
    }
    result = fi_ep_bind(fabric->signal, &fabric->av->fid, 0);
    if (result != FI_SUCCESS)
    {
        Svcs->verbose(CP_Stream, DPCriticalVerbose,
                      "could not bind endpoint to address vector, failed with "
                      "%d (%s). This is fatal.\n",
                      result, fi_strerror(result));
        return;
    }

    cq_attr.size = 0;
    cq_attr.format = FI_CQ_FORMAT_DATA;
    cq_attr.wait_obj = FI_WAIT_UNSPEC;
    cq_attr.wait_cond = FI_CQ_COND_NONE;
    result = fi_cq_open(fabric->domain, &cq_attr, &fabric->cq_signal, fabric->ctx);
    if (result != FI_SUCCESS)
    {
        Svcs->verbose(CP_Stream, DPCriticalVerbose,
                      "opening completion queue failed with %d (%s). This is fatal.\n", result,
                      fi_strerror(result));
        return;
    }

    result = fi_ep_bind(fabric->signal, &fabric->cq_signal->fid, FI_TRANSMIT | FI_RECV);
    if (result != FI_SUCCESS)
    {
        Svcs->verbose(CP_Stream, DPCriticalVerbose,
                      "could not bind endpoint to completion queue, failed "
                      "with %d (%s). This is fatal.\n",
                      result, fi_strerror(result));
        return;
    }

    result = fi_enable(fabric->signal);
    if (result != FI_SUCCESS)
    {
        Svcs->verbose(CP_Stream, DPCriticalVerbose,
                      "enable endpoint, failed with %d (%s). This is fatal.\n", result,
                      fi_strerror(result));
        return;
    }

    fi_freeinfo(originfo);
}

static void fini_fabric(struct fabric_state *fabric, CP_Services Svcs, void *CP_Stream)
{

    if (fabric->cq_manual_progress)
    {
        int result;

        fabric->cq_manual_progress->do_continue = 0;
        // make_progress() checks do_continue every 100ms and will exit.
        // Try fi_cq_signal to wake it sooner if supported.
        Svcs->verbose(CP_Stream, DPTraceVerbose, "Stopping progress thread.\n");

        result = fi_cq_signal(fabric->cq_signal);
        if (result != FI_SUCCESS)
        {
            Svcs->verbose(CP_Stream, DPTraceVerbose, "fi_cq_signal failed with %d (%s).\n", result,
                          fi_strerror(result));
            // Thread will still exit via do_continue check within 100ms.
        }

        if (fabric->pthread_id != 0)
        {
            Svcs->verbose(CP_Stream, DPTraceVerbose, "Waiting on Join thread. %p\n",
                          (void *)fabric->pthread_id);
            if (pthread_join(fabric->pthread_id, NULL) != 0)
            {
                Svcs->verbose(CP_Stream, DPCriticalVerbose, "Could not join thread.\n");
                return;
            }
            fabric->pthread_id = 0;
        }

        pthread_mutex_destroy(&fabric->cq_manual_progress->cq_event_list_mutex);

        Svcs->verbose(CP_Stream, DPTraceVerbose, "working through manual progress list\n");
        struct cq_event_list *head = fabric->cq_manual_progress->cq_event_list;
        while (head)
        {
            struct cq_event_list *next = head->next;
            free(head);
            head = next;
        }
        free(fabric->cq_manual_progress);
    }

    int res;

    do
    {
        res = fi_close((struct fid *)fabric->signal);
    } while (res == -FI_EBUSY);

    if (res != FI_SUCCESS)
    {
        Svcs->verbose(CP_Stream, DPCriticalVerbose, "could not close ep, failed with %d (%s).\n",
                      res, fi_strerror(res));
        return;
    }

    res = fi_close((struct fid *)fabric->cq_signal);
    if (res != FI_SUCCESS)
    {
        Svcs->verbose(CP_Stream, DPCriticalVerbose, "could not close cq, failed with %d (%s).\n",
                      res, fi_strerror(res));
    }

    res = fi_close((struct fid *)fabric->av);
    if (res != FI_SUCCESS)
    {
        Svcs->verbose(CP_Stream, DPCriticalVerbose, "could not close av, failed with %d (%s).\n",
                      res, fi_strerror(res));
    }
    res = fi_close((struct fid *)fabric->domain);
    if (res != FI_SUCCESS)
    {
        Svcs->verbose(CP_Stream, DPCriticalVerbose,
                      "could not close domain, failed with %d (%s).\n", res, fi_strerror(res));
        return;
    }

    pthread_mutex_lock(&fabric_mutex);
    global_fabric_refcount--;
    if (global_fabric_refcount == 0)
    {
        Svcs->verbose(CP_Stream, DPSummaryVerbose,
                      "Calling fi_close() on fabric with zero reference count.\n");
        res = fi_close((struct fid *)global_fabric);
        Svcs->verbose(CP_Stream, DPSummaryVerbose, "Return fi_close() is %d\n", res);
        if (res != FI_SUCCESS)
        {
            Svcs->verbose(CP_Stream, DPCriticalVerbose,
                          "could not close fabric, failed with %d (%s).\n", res, fi_strerror(res));
            return;
        }
        global_fabric = NULL;
    }
    else
    {
        Svcs->verbose(CP_Stream, DPSummaryVerbose,
                      "Skipping fi_close() on fabric because reference count is still %d.\n",
                      global_fabric_refcount);
    }
    pthread_mutex_unlock(&fabric_mutex);

    fi_freeinfo(fabric->info);

    if (fabric->ctx)
    {
        free(fabric->ctx);
    }

#ifdef SST_HAVE_CRAY_CXI
    if (fabric->cxi_auth_key)
    {
        free(fabric->cxi_auth_key);
    }
#endif
#ifdef SST_HAVE_CRAY_DRC
    if (Fabric->auth_key)
    {
        free(Fabric->auth_key);
    }
#endif /* SST_HAVE_CRAY_DRC */
    Svcs->verbose(CP_Stream, DPSummaryVerbose, "Returning from fini_fabric()\n");
}

typedef struct fabric_state *FabricState;

typedef struct _RdmaCompletionHandle
{
    struct fid_mr *LocalMR;
    void *CPStream;
    void *Buffer;
    size_t Length;
    int Rank;
    int Pending;
    void *PreloadBuffer;
} *RdmaCompletionHandle;

typedef struct _RdmaBufferHandle
{
    uint8_t *Block;
    uint64_t Key;
} *RdmaBufferHandle;

typedef struct _RdmaBuffer
{
    struct _RdmaBufferHandle Handle;
    uint64_t BufferLen;
    uint64_t Offset;
} *RdmaBuffer;

typedef struct _RdmaReqLogEntry
{
    size_t Offset;
    size_t Length;
} *RdmaReqLogEntry;

typedef struct _RdmaRankReqLog
{
    RdmaBuffer ReqLog;
    int Entries;
    union
    {
        int MaxEntries; // Reader Side
        int Rank;       // Writer Side
    };
    union
    {
        void *Buffer;               // Reader side
        uint64_t PreloadBufferSize; // Writer side
    };
    long BufferSize;
    union
    {
        struct fid_mr *preqbmr;       // Reader side
        struct _RdmaRankReqLog *next; // Writer side
    };
    RdmaCompletionHandle *PreloadHandles;
} *RdmaRankReqLog;

typedef struct _RdmaStepLogEntry
{
    long Timestep;
    RdmaRankReqLog RankLog;
    struct _RdmaStepLogEntry *Next;
    int Entries;
    long BufferSize;
    int WRanks;
} *RdmaStepLogEntry;

typedef struct _Rdma_RS_Stream
{
    CManager cm;
    void *CP_Stream;
    int Rank;
    FabricState Fabric;

    long PreloadStep;
    int PreloadPosted;
    RdmaStepLogEntry StepLog;
    RdmaStepLogEntry PreloadStepLog;
    struct _RdmaBuffer PreloadBuffer;
    struct fid_mr *pbmr;
    uint64_t *RecvCounter;
    int PreloadAvail;

    SstStats Stats;
    struct _SstParams *Params;
    struct _RdmaReaderContactInfo *ContactInfo;

    /* writer info */
    int WriterCohortSize;
    CP_PeerCohort PeerCohort;
    struct _RdmaWriterContactInfo *WriterContactInfo;

    fi_addr_t *WriterAddr;
    struct _RdmaBufferHandle *WriterRoll;

    int PendingReads;
    long EarlyReads;
    long TotalReads;

    void *RecvDataBuffer;
    struct fid_mr *rbmr;
    void *rbdesc;
} *Rdma_RS_Stream;

typedef struct _RdmaPerTimestepInfo
{
    uint8_t *Block;
    uint64_t Key;
} *RdmaPerTimestepInfo;

typedef struct _TimestepEntry
{
    long Timestep;
    struct _SstData *Data;
    struct _RdmaBufferHandle *DP_TimestepInfo;
    struct _TimestepEntry *Prev, *Next;
    struct fid_mr *mr;
    void *Desc;
    uint64_t Key;
    uint64_t OutstandingWrites;
    int BufferSlot;
} *TimestepList;

typedef struct _Rdma_WSR_Stream
{
    struct _Rdma_WS_Stream *WS_Stream;
    CP_PeerCohort PeerCohort;
    int ReaderCohortSize;
    struct _RdmaWriterContactInfo *WriterContactInfo;
    struct _RdmaBuffer *ReaderRoll;
    struct fid_mr *rrmr;
    fi_addr_t *ReaderAddr;
    int SelectLocked;
    int Preload;
    int SelectionPulled;
    RdmaRankReqLog PreloadReq;
    TimestepList LastReleased;
    int PreloadUsed[2];
} *Rdma_WSR_Stream;

typedef struct _Rdma_WS_Stream
{
    CManager cm;
    void *CP_Stream;
    int Rank;
    FabricState Fabric;
    int DefLocked;
    int PreloadAvail;
    TimestepList Timesteps;
    int ReaderCount;
    Rdma_WSR_Stream *Readers;
} *Rdma_WS_Stream;

typedef struct _RdmaReaderContactInfo
{
    void *RS_Stream;
    size_t Length;
    void *Address;
} *RdmaReaderContactInfo;

typedef struct _RdmaWriterContactInfo
{
    void *WS_Stream;
    size_t Length;
    void *Address;
    struct _RdmaBufferHandle ReaderRollHandle;
} *RdmaWriterContactInfo;

static TimestepList GetStep(Rdma_WS_Stream Stream, long Timestep)
{
    TimestepList Step;

    pthread_mutex_lock(&ts_mutex);
    Step = Stream->Timesteps;
    while (Step && Step->Timestep != Timestep)
    {
        Step = Step->Prev;
    }
    pthread_mutex_unlock(&ts_mutex);

    return (Step);
}

#ifdef SST_HAVE_CRAY_CXI
static int get_cxi_auth_key_from_env(CP_Services Svcs, void *CP_Stream, struct _SstParams *Params,
                                     struct cxi_auth_key *key, char **used_device)
{
    int vni, first_vni, second_vni, svc_id;

    // Just some safety against faulty strings in string processing.
    size_t const no_infinite_loops = 10000;

    // struct cxi_auth_key {
    //     /* The CXI service assigned to the Domain and Endpoints. A CXI
    //     service
    //     * is associated with a set of local resource limits, VNIs, and
    //     Traffic
    //     * Classes.
    //     *
    //     * The svc_id used by an OFI Domain must match all Endpoints belonging
    //     * to the Domain.
    //     */
    //     uint32_t svc_id;

    //     /* The Virtual Network ID (VNI) assigned to the Endpoint. Two
    //     Endpoints
    //     * must use the same VNI in order to communicate.
    //     *
    //     * Note that while the CXI service may define one or more VNIs which a
    //     * process can access, an Endpoint is assigned to only one.
    //     */
    //     uint16_t vni;
    // };

    // typical value SLINGSHOT_DEVICES=cxi0,cxi1,cxi2,cxi3
    char const *slingshot_devices = getenv("SLINGSHOT_DEVICES");
    char const *preferred_device = get_preferred_domain(Params);

    if ((preferred_device && strncmp("cxi", preferred_device, 3) != 0) || !slingshot_devices)
    {
        return EXIT_FAILURE;
    }
    if (!preferred_device)
    {
        preferred_device = get_numa_local_domain();
    }

    /*
     * In the following loop, find out if the preferred_device is found within
     * the slingshot_devices.
     * If the preferred_device is NULL, just pick the first.
     * Upon success, modifies the output parameter used_device and stores
     * the retrieved device index.
     */
    size_t device_index = 0;
    for (size_t no_infinite_loop_counter = 0;; ++device_index, ++no_infinite_loop_counter)
    {
        if (no_infinite_loop_counter > no_infinite_loops)
        {
            return EXIT_FAILURE;
        }

        // Are we at the end of the environment variable?
        int found_end = 0;

        // Find out the length of the current item in slingshot_devices.
        size_t find_end_of_current_string = 0;
        for (size_t no_infinite_loop_inner_counter = 0;;
             ++find_end_of_current_string, ++no_infinite_loop_inner_counter)
        {
            if (no_infinite_loop_inner_counter > no_infinite_loops)
            {
                return EXIT_FAILURE;
            }

            switch (slingshot_devices[find_end_of_current_string])
            {
            case '\0':
                found_end = 1;
                goto break_first_loop;
            case ',':
                goto break_first_loop;
            default:
                break;
            }
        }
    break_first_loop:;
        int use_this_device = !preferred_device || (strncmp(preferred_device, slingshot_devices,
                                                            find_end_of_current_string) == 0);
        if (use_this_device)
        {
            char *construct_used_device = malloc(find_end_of_current_string + 1);
            memcpy(construct_used_device, slingshot_devices, find_end_of_current_string);
            construct_used_device[find_end_of_current_string] = '\0';
            *used_device = construct_used_device;
            break;
        }
        else if (found_end)
        {
            return EXIT_FAILURE;
        }
        else
        {
            // go to next iteration
            slingshot_devices += find_end_of_current_string + 1;
        }
    }

    Svcs->verbose(CP_Stream, DPTraceVerbose, "Found device %s at index %zu\n", *used_device,
                  device_index);

    // typical value SLINGSHOT_VNIS=4576,4530
    char const *vni_env_str = getenv("SLINGSHOT_VNIS");
    if (!vni_env_str)
    {
        return EXIT_FAILURE;
    }

    // typical value SLINGSHOT_SVC_IDS=5,5,5,5
    char const *svc_ids_env_str = getenv("SLINGSHOT_SVC_IDS");
    if (!svc_ids_env_str)
    {
        return EXIT_FAILURE;
    }

    {
        int num_vnis = sscanf(vni_env_str, "%d,%d", &first_vni, &second_vni);
        switch (num_vnis)
        {
        // first VNI is the subjob's VNI
        case 1:
            Svcs->verbose(CP_Stream, DPTraceVerbose, "Using first vni.\n");
            vni = first_vni;
            break;
        // if present, the second VNI is the containing job's VNI
        // the first VNI belongs to the subjob
        case 2:
            Svcs->verbose(CP_Stream, DPTraceVerbose, "Using second vni.\n");
            vni = second_vni;
            break;
        default:
            return EXIT_FAILURE;
        }
    }

    {
        // Pick the service ID according to the device_index found above.
        for (size_t svc_id_index = 0; svc_id_index < device_index; ++svc_id_index)
        {
            for (size_t no_infinite_loop_counter = 0;; ++no_infinite_loop_counter)
            {
                if (no_infinite_loop_counter > no_infinite_loops)
                {
                    return EXIT_FAILURE;
                }

                switch (*(svc_ids_env_str++))
                {
                case ',':
                    goto break_second_loop;
                case '\0':
                    return EXIT_FAILURE;
                default:
                    continue;
                }
            }
        break_second_loop:;
        }

        int num_svc_ids = sscanf(svc_ids_env_str, "%d", &svc_id);
        switch (num_svc_ids)
        {
        case 1:
            break;
        default:
            return EXIT_FAILURE;
        }
    }

    key->vni = vni;
    key->svc_id = svc_id;

    return EXIT_SUCCESS;
}

static int get_cxi_auth_key_from_writer(struct cxi_auth_key *key, attr_list WriterContact)
{
    long vni;
    if (!get_long_attr(WriterContact, attr_atom_from_string("vni"), &vni))
    {
        return EXIT_FAILURE;
    }
    key->vni = (uint16_t)vni;
    return EXIT_SUCCESS;
}

/*
 * Returns 1 if `writer_vni` appears in the comma-separated SLINGSHOT_VNIS env
 * value (e.g. "4576,4530"), 0 otherwise.  If SLINGSHOT_VNIS is unset, returns 0.
 */
static int writer_vni_in_local_env(uint16_t writer_vni)
{
    char const *vni_env_str = getenv("SLINGSHOT_VNIS");
    if (!vni_env_str)
    {
        return 0;
    }
    char const *p = vni_env_str;
    while (*p)
    {
        char *end = NULL;
        long v = strtol(p, &end, 10);
        if (end == p)
        {
            break;
        }
        if ((uint16_t)v == writer_vni)
        {
            return 1;
        }
        p = end;
        if (*p == ',')
        {
            ++p;
        }
        else
        {
            break;
        }
    }
    return 0;
}
#endif

typedef enum
{
    ProgressThreadUnspecified,
    ProgressThreadYes,
    ProgressThreadNo
} ProgressThread;

static ProgressThread use_progress_thread()
{
    size_t const max_len = 4;
    char const *use_progress_thread_envvar = getenv("FABRIC_PROGRESS_THREAD");
    char use_progress_thread[max_len];

    if (!use_progress_thread_envvar)
    {
        return ProgressThreadUnspecified;
    }

    strncpy(use_progress_thread, use_progress_thread_envvar, max_len);
    for (size_t i = 0; i < max_len; ++i)
    {
        use_progress_thread[i] = (char)tolower((int)use_progress_thread[i]);
    }

    if (use_progress_thread_envvar && ((strncmp(use_progress_thread, "1", max_len) == 0) ||
                                       (strncmp(use_progress_thread, "yes", max_len) == 0) ||
                                       (strncmp(use_progress_thread, "on", max_len) == 0)))
    {
        return ProgressThreadYes;
    }
    else
    {
        return ProgressThreadNo;
    }
}

// Called by writer as well as by the reader.
// For the writer, a separate progress thread is not needed as the reader will
// make explicit synchronous progress upon requesting data.
// In consequence, a progress thread is by default only launched on the writer
// side under the condition that the fabric indicates manual data progress.
// This behavior can be overridden using the environment variable `FABRIC_PROGRESS_THREAD`.
// Use cases for this:
//
// 1. Turn on a progress thread on the reader side as well for making progress
//    asynchronously in the background.
// 2. The tcp provider claims that it supports automatic progress, but seems to hang up
//    if a progress thread is not launched on the writer side.
//    The env. var. can be used when the fabric behavior does not match its promises.
// 3. If for any reason the use of progress threads causes trouble, they can be turned
//    off this way.
static int init_progress_thread(FabricState fabric, CP_Services Svcs, void *CP_Stream,
                                int is_reader)
{
    int do_init_thread = 1;
    switch (use_progress_thread())
    {
    case ProgressThreadUnspecified:
        if (is_reader)
        {
            // Reader does not need to launch a thread for making progress as it
            // will naturally arrive at points where it can make progress
            // synchronously.
            // In this case, just initiate the progress queue (struct cq_manual_progress)
            // so the reader knows to make progress at those points.
            do_init_thread = 0;
        }

        if (fabric->info->domain_attr->data_progress != FI_PROGRESS_MANUAL)
        {
            Svcs->verbose(CP_Stream, DPTraceVerbose,
                          "Using the fabric's automatic progress capability.\n");
            return EXIT_SUCCESS;
        }
        else if (is_reader)
        {
            Svcs->verbose(
                CP_Stream, DPTraceVerbose,
                "Fabric requires manual progress, will make progress synchronously (reader). "
                "Specify environment variable FABRIC_PROGRESS_THREAD=1 to make progress in the "
                "background.\n");
        }
        else
        {
            Svcs->verbose(CP_Stream, DPTraceVerbose,
                          "Using a separate thread to comply with the fabric's manual progress "
                          "preference (writer).\n");
        }
        break;
    case ProgressThreadYes:
        Svcs->verbose(CP_Stream, DPTraceVerbose,
                      "Using a separate thread for manual progress upon user request.\n");
        break;
    case ProgressThreadNo:
        Svcs->verbose(CP_Stream, DPTraceVerbose,
                      "Not using a separate thread for manual progress upon user request.\n");
        return EXIT_SUCCESS;
    }

    struct cq_manual_progress *manual_progress = malloc(sizeof(struct cq_manual_progress));

    manual_progress->cq_signal = fabric->cq_signal;
    if (pthread_mutex_init(&manual_progress->cq_event_list_mutex, NULL) != 0)
    {
        Svcs->verbose(CP_Stream, DPCriticalVerbose, "Could not init mutex.\n");
        return EXIT_FAILURE;
    }
    manual_progress->cq_event_list = NULL;
    manual_progress->cq_event_list_filled = 0;
    manual_progress->Svcs = Svcs;
    manual_progress->Stream = CP_Stream;
    manual_progress->do_continue = 1;
    pthread_cond_init(&manual_progress->cq_even_list_signal, NULL);

    fabric->cq_manual_progress = manual_progress;

    if (do_init_thread)
    {
        if (pthread_create(&fabric->pthread_id, NULL, &make_progress, fabric->cq_manual_progress) !=
            0)
        {
            Svcs->verbose(CP_Stream, DPCriticalVerbose, "Could not start thread.\n");
            return EXIT_FAILURE;
        }
    }
    else
    {
        fabric->pthread_id = 0;
    }

    return EXIT_SUCCESS;
}

static DP_RS_Stream RdmaInitReader(CP_Services Svcs, void *CP_Stream, void **ReaderContactInfoPtr,
                                   struct _SstParams *Params, attr_list WriterContact,
                                   SstStats Stats)
{
    Rdma_RS_Stream Stream = malloc(sizeof(struct _Rdma_RS_Stream));
    SMPI_Comm comm = Svcs->getMPIComm(CP_Stream);
    RdmaReaderContactInfo ContactInfo = malloc(sizeof(struct _RdmaReaderContactInfo));
    FabricState Fabric;
    char *PreloadEnv = NULL;

    memset(Stream, 0, sizeof(*Stream));
    Stream->Fabric = calloc(1, sizeof(*Fabric));

    Fabric = Stream->Fabric;

    /*
     * save the CP_stream value of later use
     */
    Stream->CP_Stream = CP_Stream;
    Stream->Stats = Stats;

    SMPI_Comm_rank(comm, &Stream->Rank);

    *ReaderContactInfoPtr = NULL;

    ContactInfo->RS_Stream = Stream;

    if (Params)
    {
        Stream->Params = malloc(sizeof(*Stream->Params));
        memcpy(Stream->Params, Params, sizeof(*Params));
    }

    PreloadEnv = getenv("SST_DP_PRELOAD");
    if (PreloadEnv && (strcmp(PreloadEnv, "1") == 0 || strcmp(PreloadEnv, "yes") == 0 ||
                       strcmp(PreloadEnv, "Yes") == 0 || strcmp(PreloadEnv, "YES") == 0))
    {
        if (Stream->Rank == 0)
        {
            Svcs->verbose(CP_Stream, DPCriticalVerbose,
                          "SST_DP_PRELOAD is ignored: learned preload in the RDMA data "
                          "plane is disabled.\n");
        }
    }
    Stream->PreloadAvail = 0;

    char *required_device = NULL;
#ifdef SST_HAVE_CRAY_CXI
    struct
    {
        struct cxi_auth_key key;
        int valid;
    } tagged_key;

    /*
     * The svc_id of the key must match the device that this particular reader
     * connects with.
     * The vni (virtual network ID) must be the same across all communicating
     * instances (get this from the writer).
     */

    tagged_key.valid =
        get_cxi_auth_key_from_env(Svcs, CP_Stream, Params, &tagged_key.key, &required_device);

    if (tagged_key.valid == EXIT_SUCCESS &&
        get_cxi_auth_key_from_writer(&tagged_key.key, WriterContact) == EXIT_SUCCESS)
    {
        Svcs->verbose(CP_Stream, DPSummaryVerbose, "Reader found CXI auth key: %d %d\n",
                      tagged_key.key.vni, tagged_key.key.svc_id);
        if (Stream->Rank == 0 && !writer_vni_in_local_env(tagged_key.key.vni))
        {
            char const *local_vnis = getenv("SLINGSHOT_VNIS");
            Svcs->verbose(CP_Stream, DPCriticalVerbose,
                          "WARNING: SST RDMA DataPlane: writer's CXI VNI %u is not "
                          "present in this process's SLINGSHOT_VNIS=\"%s\".  "
                          "The kernel CXI driver will refuse to open a fabric with "
                          "a VNI not allocated to this job, so libfabric fi_getinfo() "
                          "is expected to fail with -61 (No data available) and the "
                          "reader open will not complete.  On HPE Cray EX systems "
                          "(Perlmutter, Frontier) Slingshot VNIs are per-allocation "
                          "and there is no supported mechanism to share a VNI across "
                          "two independent Slurm jobs.  Launch writer and reader in "
                          "the same Slurm allocation: as multiple srun steps in one "
                          "job, as a single MPMD srun (writer : reader), or as a "
                          "Slurm heterogeneous job.\n",
                          (unsigned)tagged_key.key.vni, local_vnis ? local_vnis : "(unset)");
        }
        Stream->Fabric->cxi_auth_key = calloc(1, sizeof(struct cxi_auth_key));
        memcpy(Stream->Fabric->cxi_auth_key, &tagged_key.key, sizeof(struct cxi_auth_key));
    }
    else
    {
        Svcs->verbose(CP_Stream, DPSummaryVerbose, "Reader found no CXI auth key\n");
    }
#endif

#ifdef SST_HAVE_CRAY_DRC
    int attr_cred, try_left, rc;
    if (!get_int_attr(WriterContact, attr_atom_from_string("RDMA_DRC_KEY"), &attr_cred))
    {
        Svcs->verbose(CP_Stream, DPCriticalVerbose, "Didn't find DRC credential for Cray RDMA\n");
        return NULL;
    }
    Fabric->credential = attr_cred;

    try_left = DP_DRC_MAX_TRY;
    rc = drc_access(Fabric->credential, 0, &Fabric->drc_info);
    while (rc != DRC_SUCCESS && try_left--)
    {
        usleep(DP_DRC_WAIT_USEC);
        rc = drc_access(Fabric->credential, 0, &Fabric->drc_info);
    }
    if (rc != DRC_SUCCESS)
    {
        Svcs->verbose(CP_Stream, DPCriticalVerbose,
                      "Could not access DRC credential. Last failed with %d.\n", rc);
    }

    Fabric->auth_key = malloc(sizeof(*Fabric->auth_key));
    Fabric->auth_key->type = GNIX_AKT_RAW;
    Fabric->auth_key->raw.protection_key = drc_get_first_cookie(Fabric->drc_info);
    Svcs->verbose(CP_Stream, "Using protection key %08x.\n", DPSummaryVerbose,
                  Fabric->auth_key->raw.protection_key);

#endif /* SST_HAVE_CRAY_DRC */

    init_fabric(Stream->Fabric, Stream->Params, Svcs, CP_Stream, required_device);
    if (required_device)
    {
        free(required_device);
    }
    if (!Fabric->info)
    {
        Svcs->verbose(CP_Stream, DPCriticalVerbose, "Could not find a valid transport fabric.\n");
        return NULL;
    }

    if (init_progress_thread(Fabric, Svcs, CP_Stream, /* is_reader = */ 1) == EXIT_FAILURE)
    {
        return NULL;
    }

    ContactInfo->Length = Fabric->info->src_addrlen;
    ContactInfo->Address = malloc(ContactInfo->Length);
    int error_code = fi_getname((fid_t)Fabric->signal, ContactInfo->Address, &ContactInfo->Length);
    if (error_code == -FI_ETOOSMALL)
    {
        // Try again, fabric info might have under-reported the address length
        ContactInfo->Address = realloc(ContactInfo->Address, ContactInfo->Length);
        error_code = fi_getname((fid_t)Fabric->signal, ContactInfo->Address, &ContactInfo->Length);
    }
    if (guard_fi_return(error_code, Svcs, CP_Stream,
                        "[RdmaInitWriterPerReader] fi_getname() failed with") != FI_SUCCESS)
    {
        return NULL;
    }
    if (Stream->Fabric->info->addr_format == FI_ADDR_STR)
    {
        Svcs->verbose(Stream, DPSummaryVerbose, "Reader address: %s\n",
                      (char const *)ContactInfo->Address);
    }

    Stream->PreloadStep = -1;
    Stream->ContactInfo = ContactInfo;
    Stream->PreloadPosted = 0;
    Stream->PendingReads = 0;
    Stream->RecvCounter = NULL;
    Stream->EarlyReads = 0;
    Stream->TotalReads = 0;

    *ReaderContactInfoPtr = ContactInfo;

    return Stream;
}

static void RdmaReadPatternLocked(CP_Services Svcs, DP_WSR_Stream WSRStream_v,
                                  long EffectiveTimestep)
{
    Rdma_WSR_Stream WSR_Stream = (Rdma_WSR_Stream)WSRStream_v;
    Rdma_WS_Stream WS_Stream = WSR_Stream->WS_Stream;

    if (WS_Stream->PreloadAvail)
    {
        if (WS_Stream->Rank == 0)
        {
            Svcs->verbose(WS_Stream->CP_Stream, DPTraceVerbose, "read pattern is locked\n");
        }
        WSR_Stream->SelectLocked = EffectiveTimestep;
        WSR_Stream->Preload = 1;
    }
    else if (WS_Stream->Rank == 0)
    {
        Svcs->verbose(WS_Stream->CP_Stream, DPSummaryVerbose,
                      "RDMA dataplane is ignoring a read pattern lock notification "
                      "because preloading is disabled.\n");
    }
}

static void RdmaWritePatternLocked(CP_Services Svcs, DP_RS_Stream Stream_v, long EffectiveTimestep)
{
    Rdma_RS_Stream Stream = (Rdma_RS_Stream)Stream_v;

    if (Stream->PreloadAvail)
    {
        Stream->PreloadStep = EffectiveTimestep;
        if (Stream->Rank == 0)
        {
            Svcs->verbose(Stream->CP_Stream, DPSummaryVerbose, "write pattern is locked.\n");
        }
    }
    else if (Stream->Rank == 0)
    {
        Svcs->verbose(Stream->CP_Stream, DPSummaryVerbose,
                      "RDMA dataplane is ignoring a write pattern lock notification "
                      "because preloading is disabled.\n");
    }
}

static DP_WS_Stream RdmaInitWriter(CP_Services Svcs, void *CP_Stream, struct _SstParams *Params,
                                   attr_list DPAttrs, SstStats Stats)
{
    Rdma_WS_Stream Stream = malloc(sizeof(struct _Rdma_WS_Stream));
    SMPI_Comm comm = Svcs->getMPIComm(CP_Stream);
    char *PreloadEnv;
    FabricState Fabric;

    memset(Stream, 0, sizeof(struct _Rdma_WS_Stream));

    SMPI_Comm_rank(comm, &Stream->Rank);

    PreloadEnv = getenv("SST_DP_PRELOAD");
    if (PreloadEnv && (strcmp(PreloadEnv, "1") == 0 || strcmp(PreloadEnv, "yes") == 0 ||
                       strcmp(PreloadEnv, "Yes") == 0 || strcmp(PreloadEnv, "YES") == 0))
    {
        if (Stream->Rank == 0)
        {
            Svcs->verbose(CP_Stream, DPCriticalVerbose,
                          "SST_DP_PRELOAD is ignored: learned preload in the RDMA data "
                          "plane is disabled.\n");
        }
    }
    Stream->PreloadAvail = 0;

    Stream->Fabric = calloc(1, sizeof(struct fabric_state));
    Fabric = Stream->Fabric;

    char *required_device = NULL;
#ifdef SST_HAVE_CRAY_CXI
    struct
    {
        struct cxi_auth_key key;
        int valid;
    } tagged_key;

    /*
     * The svc_id of the key must match the device that this particular writer
     * connects with.
     * The vni (virtual network ID) must be the same across all communicating
     * instances (use the one seen by rank 0).
     */
    tagged_key.valid =
        get_cxi_auth_key_from_env(Svcs, CP_Stream, Params, &tagged_key.key, &required_device);

    // Ensure that all writers use the same virtual network ID
    SMPI_Bcast(&tagged_key.key.vni, sizeof(tagged_key.key.vni), SMPI_BYTE, 0, comm);

    if (tagged_key.valid == EXIT_SUCCESS)
    {
        Svcs->verbose(CP_Stream, DPSummaryVerbose, "Writer found CXI auth key: %d %d\n",
                      tagged_key.key.vni, tagged_key.key.svc_id);

        set_long_attr(DPAttrs, attr_atom_from_string("vni"), tagged_key.key.vni);
        Stream->Fabric->cxi_auth_key = calloc(1, sizeof(struct cxi_auth_key));
        memcpy(Stream->Fabric->cxi_auth_key, &tagged_key.key, sizeof(struct cxi_auth_key));
    }
    else
    {
        Svcs->verbose(CP_Stream, DPSummaryVerbose, "Writer found no CXI auth key");
    }
#endif

#ifdef SST_HAVE_CRAY_DRC
    int try_left, rc;
    if (Stream->Rank == 0)
    {
        rc = drc_acquire(&Fabric->credential, DRC_FLAGS_FLEX_CREDENTIAL);
        if (rc != DRC_SUCCESS)
        {
            Svcs->verbose(CP_Stream, DPCriticalVerbose,
                          "Could not acquire DRC credential. Failed with %d.\n", rc);
            goto err_out;
        }
        else
        {
            Svcs->verbose(CP_Stream, DPTraceDupVerbose, "DRC acquired credential id %d.\n",
                          Fabric->credential);
        }
    }

    SMPI_Bcast(&Fabric->credential, sizeof(Fabric->credential), SMPI_BYTE, 0, comm);

    try_left = DP_DRC_MAX_TRY;
    rc = drc_access(Fabric->credential, 0, &Fabric->drc_info);
    while (rc != DRC_SUCCESS && try_left--)
    {
        usleep(DP_DRC_WAIT_USEC);
        rc = drc_access(Fabric->credential, 0, &Fabric->drc_info);
    }
    if (rc != DRC_SUCCESS)
    {
        Svcs->verbose(CP_Stream, DPCriticalVerbose,
                      "Could not access DRC credential. Last failed with %d.\n", rc);
        goto err_out;
    }

    Fabric->auth_key = malloc(sizeof(*Fabric->auth_key));
    Fabric->auth_key->type = GNIX_AKT_RAW;
    Fabric->auth_key->raw.protection_key = drc_get_first_cookie(Fabric->drc_info);
    Svcs->verbose(CP_Stream, DPTraceDupVerbose, "Using protection key %08x.\n",
                  Fabric->auth_key->raw.protection_key);
    long attr_cred = Fabric->credential;
    set_long_attr(DPAttrs, attr_atom_from_string("RDMA_DRC_CRED"), attr_cred);
#endif /* SST_HAVE_CRAY_DRC */

    init_fabric(Stream->Fabric, Params, Svcs, CP_Stream, required_device);
    if (required_device)
    {
        free(required_device);
    }
    Fabric = Stream->Fabric;
    if (!Fabric->info)
    {
        Svcs->verbose(CP_Stream, DPTraceDupVerbose, "Could not find a valid transport fabric.\n");
        goto err_out;
    }

    Svcs->verbose(CP_Stream, DPTraceDupVerbose, "Fabric Parameters:\n%s\n",
                  fi_tostr(Fabric->info, FI_TYPE_INFO));

    if (init_progress_thread(Fabric, Svcs, CP_Stream, /* is_reader = */ 0) == EXIT_FAILURE)
    {
        goto err_out;
    }

    /*
     * save the CP_stream value of later use
     */
    Stream->CP_Stream = CP_Stream;

    Stream->DefLocked = -1;

    return (void *)Stream;

err_out:
    if (Stream)
    {
        if (Stream->Fabric)
        {
            free(Stream->Fabric);
        }
        free(Stream);
    }
    return (NULL);
}

static DP_WSR_Stream RdmaInitWriterPerReader(CP_Services Svcs, DP_WS_Stream WS_Stream_v,
                                             int readerCohortSize, CP_PeerCohort PeerCohort,
                                             void **providedReaderInfo_v,
                                             void **WriterContactInfoPtr)
{
    Rdma_WS_Stream WS_Stream = (Rdma_WS_Stream)WS_Stream_v;
    Rdma_WSR_Stream WSR_Stream = malloc(sizeof(*WSR_Stream));
    FabricState Fabric = WS_Stream->Fabric;
    RdmaWriterContactInfo ContactInfo;
    RdmaReaderContactInfo *providedReaderInfo = (RdmaReaderContactInfo *)providedReaderInfo_v;
    RdmaBufferHandle ReaderRollHandle;
    int i;

    WSR_Stream->WS_Stream = WS_Stream; /* pointer to writer struct */
    WSR_Stream->PeerCohort = PeerCohort;

    WSR_Stream->ReaderCohortSize = readerCohortSize;

    WSR_Stream->ReaderAddr = calloc(readerCohortSize, sizeof(*WSR_Stream->ReaderAddr));

    for (i = 0; i < readerCohortSize; i++)
    {
        if (fi_av_insert(Fabric->av, providedReaderInfo[i]->Address, 1, &WSR_Stream->ReaderAddr[i],
                         0, NULL) < 1)
        {

            Svcs->verbose(WS_Stream->CP_Stream, DPCriticalVerbose,
                          "[RdmaInitWRiterPerReader] Failed inserting address "
                          "into vector\n");
            return NULL;
        }
        Svcs->verbose(WS_Stream->CP_Stream, DPTraceDupVerbose,
                      "Received contact info for RS_Stream %p, WSR Rank %d\n",
                      providedReaderInfo[i]->RS_Stream, i);
    }

    /*
     * add this writer-side reader-specific stream to the parent writer stream
     * structure
     */
    pthread_mutex_lock(&wsr_mutex);
    WS_Stream->Readers =
        realloc(WS_Stream->Readers, sizeof(*WSR_Stream) * (WS_Stream->ReaderCount + 1));
    WS_Stream->Readers[WS_Stream->ReaderCount] = WSR_Stream;
    WS_Stream->ReaderCount++;
    pthread_mutex_unlock(&wsr_mutex);

    ContactInfo = calloc(1, sizeof(struct _RdmaWriterContactInfo));
    ContactInfo->WS_Stream = WSR_Stream;

    ContactInfo->Length = Fabric->info->src_addrlen;
    ContactInfo->Address = malloc(ContactInfo->Length);
    int error_code = fi_getname((fid_t)Fabric->signal, ContactInfo->Address, &ContactInfo->Length);
    if (error_code == -FI_ETOOSMALL)
    {
        // Try again, fabric info might have under-reported the address length
        ContactInfo->Address = realloc(ContactInfo->Address, ContactInfo->Length);
        error_code = fi_getname((fid_t)Fabric->signal, ContactInfo->Address, &ContactInfo->Length);
    }
    if (guard_fi_return(error_code, Svcs, WS_Stream->CP_Stream,
                        "[RdmaInitWriterPerReader] fi_getname() failed with") != FI_SUCCESS)
    {
        return NULL;
    }
    if (Fabric->info->addr_format == FI_ADDR_STR)
    {
        Svcs->verbose(WS_Stream->CP_Stream, DPSummaryVerbose, "Writer address: %s\n",
                      (char const *)ContactInfo->Address);
    }

    ReaderRollHandle = &ContactInfo->ReaderRollHandle;
    ReaderRollHandle->Block = calloc(readerCohortSize, sizeof(struct _RdmaBuffer));
    sst_fi_mr_reg(Svcs, WS_Stream->CP_Stream, Fabric->domain, ReaderRollHandle->Block,
                  readerCohortSize * sizeof(struct _RdmaBuffer), FI_REMOTE_WRITE, 0, 0, 0,
                  &WSR_Stream->rrmr, Fabric->ctx, Fabric->signal,
                  Fabric->info->domain_attr->mr_mode);
    ReaderRollHandle->Key = fi_mr_key(WSR_Stream->rrmr);

    WSR_Stream->WriterContactInfo = ContactInfo;

    WSR_Stream->ReaderRoll = malloc(sizeof(struct _RdmaBuffer));
    WSR_Stream->ReaderRoll->Handle = *ReaderRollHandle;
    WSR_Stream->ReaderRoll->BufferLen = readerCohortSize * sizeof(struct _RdmaBuffer);

    WSR_Stream->Preload = 0;
    WSR_Stream->SelectionPulled = 0;
    WSR_Stream->SelectLocked = -1;

    WSR_Stream->LastReleased = NULL;

    *WriterContactInfoPtr = ContactInfo;

    return WSR_Stream;
}

static void RdmaProvideWriterDataToReader(CP_Services Svcs, DP_RS_Stream RS_Stream_v,
                                          int writerCohortSize, CP_PeerCohort PeerCohort,
                                          void **providedWriterInfo_v)
{
    Rdma_RS_Stream RS_Stream = (Rdma_RS_Stream)RS_Stream_v;
    FabricState Fabric = RS_Stream->Fabric;
    RdmaWriterContactInfo *providedWriterInfo = (RdmaWriterContactInfo *)providedWriterInfo_v;

    RS_Stream->PeerCohort = PeerCohort;
    RS_Stream->WriterCohortSize = writerCohortSize;
    RS_Stream->WriterAddr = calloc(writerCohortSize, sizeof(*RS_Stream->WriterAddr));
    RS_Stream->WriterRoll = calloc(writerCohortSize, sizeof(*RS_Stream->WriterRoll));

    /*
     * make a copy of writer contact information (original will not be
     * preserved)
     */
    RS_Stream->WriterContactInfo = malloc(sizeof(struct _RdmaWriterContactInfo) * writerCohortSize);

    for (int i = 0; i < writerCohortSize; i++)
    {
        RS_Stream->WriterContactInfo[i].WS_Stream = providedWriterInfo[i]->WS_Stream;
        if (fi_av_insert(Fabric->av, providedWriterInfo[i]->Address, 1, &RS_Stream->WriterAddr[i],
                         0, NULL) < 1)
        {
            Svcs->verbose(RS_Stream->CP_Stream, DPCriticalVerbose,
                          "[RdmaProvideWriterDataToReader] "
                          "Failed inserting address "
                          "into vector\n");
            return;
        }
        RS_Stream->WriterRoll[i] = providedWriterInfo[i]->ReaderRollHandle;
        Svcs->verbose(RS_Stream->CP_Stream, DPTraceDupVerbose,
                      "Received contact info for WS_stream %p, WSR Rank %d\n",
                      RS_Stream->WriterContactInfo[i].WS_Stream, i);
    }
}

static void LogRequest(CP_Services Svcs, Rdma_RS_Stream RS_Stream, int Rank, long Timestep,
                       size_t Offset, size_t Length)
{
    RdmaStepLogEntry *StepLog_p;
    RdmaStepLogEntry StepLog;
    RdmaBuffer LogEntry;
    size_t ReqLogSize;
    int LogIdx;

    StepLog_p = &(RS_Stream->StepLog);
    while (*StepLog_p && Timestep < (*StepLog_p)->Timestep)
    {
        StepLog_p = &((*StepLog_p)->Next);
    }

    if (!(*StepLog_p) || (*StepLog_p)->Timestep != Timestep)
    {
        StepLog = malloc(sizeof(*StepLog));
        StepLog->RankLog = calloc(RS_Stream->WriterCohortSize, sizeof(*StepLog->RankLog));
        StepLog->Timestep = Timestep;
        StepLog->Next = *StepLog_p;
        StepLog->BufferSize = 0;
        StepLog->WRanks = 0;
        *StepLog_p = StepLog;
    }
    else
    {
        StepLog = *StepLog_p;
    }

    StepLog->BufferSize += Length;
    StepLog->Entries++;
    if (!StepLog->RankLog[Rank].ReqLog)
    {
        ReqLogSize = (REQ_LIST_GRAN * sizeof(struct _RdmaRankReqLog)) +
                     sizeof(uint64_t); // extra uint64_t for the preload buffer key
        StepLog->RankLog[Rank].ReqLog = calloc(1, ReqLogSize);
        StepLog->RankLog[Rank].MaxEntries = REQ_LIST_GRAN;
        StepLog->WRanks++;
    }
    if (StepLog->RankLog[Rank].MaxEntries == StepLog->RankLog[Rank].Entries)
    {
        StepLog->RankLog[Rank].MaxEntries *= 2;
        ReqLogSize =
            (StepLog->RankLog[Rank].MaxEntries * sizeof(struct _RdmaRankReqLog)) + sizeof(uint64_t);
        StepLog->RankLog[Rank].ReqLog = realloc(StepLog->RankLog[Rank].ReqLog, ReqLogSize);
    }
    StepLog->RankLog[Rank].BufferSize += Length;
    LogIdx = StepLog->RankLog[Rank].Entries++;
    LogEntry = &StepLog->RankLog[Rank].ReqLog[LogIdx];
    LogEntry->BufferLen = Length;
    LogEntry->Offset = Offset;
    LogEntry->Handle.Block = NULL;
}

static int WaitForAnyPull(CP_Services Svcs, Rdma_RS_Stream Stream);

static ssize_t PostRead(CP_Services Svcs, Rdma_RS_Stream RS_Stream, int Rank, long Timestep,
                        size_t Offset, size_t Length, void *Buffer, RdmaBufferHandle Info,
                        RdmaCompletionHandle *ret_v)
{
    FabricState Fabric = RS_Stream->Fabric;
    fi_addr_t SrcAddress = RS_Stream->WriterAddr[Rank];
    void *LocalDesc = NULL;
    uint8_t *Addr;
    RdmaCompletionHandle ret;
    ssize_t rc;

    *ret_v = malloc(sizeof(struct _RdmaCompletionHandle));
    ret = *ret_v;
    ret->Pending = 1;

    while (RS_Stream->PendingReads > DP_PENDING_READ_LIMIT)
    {
        WaitForAnyPull(Svcs, RS_Stream);
    }

    if (Fabric->local_mr_req)
    {
        // register dest buffer
        sst_fi_mr_reg(Svcs, RS_Stream->CP_Stream, Fabric->domain, Buffer, Length, FI_READ, 0, 0, 0,
                      &ret->LocalMR, Fabric->ctx, Fabric->signal,
                      Fabric->info->domain_attr->mr_mode);
        LocalDesc = fi_mr_desc(ret->LocalMR);
    }

    if (Fabric->mr_virt_addr)
    {
        Addr = Info->Block + Offset;
    }
    else
    {
        Addr = NULL;
        Addr += Offset;
    }

    Svcs->verbose(RS_Stream->CP_Stream, DPTraceVerbose,
                  "Remote read target is Rank %d (Offset = %zi, Length = %zi)\n", Rank, Offset,
                  Length);

    do
    {
        rc = fi_read(Fabric->signal, Buffer, Length, LocalDesc, SrcAddress, (uint64_t)Addr,
                     Info->Key, ret);
        if (Fabric->cq_manual_progress && Fabric->pthread_id == 0)
        {
            /*
             * Cannot make a blocking call here since maybe the fi_read() task
             * above did not register, so there is nothing to wait for.
             * Need to specify either a timeout or call this non-blockingly
             * (i.e. timeout=0) to ensure that this returns.
             */
            make_some_progress(Fabric->cq_manual_progress, 0, NULL, 0);
        }
    } while (rc == -EAGAIN);

    if (rc != 0)
    {
        Svcs->verbose(RS_Stream->CP_Stream, DPCriticalVerbose, "fi_read failed with code %d.\n",
                      rc);
        return (rc);
    }
    else
    {

        Svcs->verbose(RS_Stream->CP_Stream, DPTraceVerbose,
                      "Posted RDMA get for Writer Rank %d for handle %p\n", Rank, (void *)ret);
        RS_Stream->PendingReads++;
    }

    return (rc);
}

static RdmaBuffer GetRequest(Rdma_RS_Stream Stream, RdmaStepLogEntry StepLog, int Rank,
                             size_t Offset, size_t Length)
{

    RdmaRankReqLog RankLog = &StepLog->RankLog[Rank];
    RdmaBuffer Req;
    int i;

    for (i = 0; i < RankLog->Entries; i++)
    {
        Req = &RankLog->ReqLog[i];
        if (Req->BufferLen == Length && Req->Offset == Offset)
        {
            return (Req);
        }
    }

    return (NULL);
}

static void *RdmaReadRemoteMemory(CP_Services Svcs, DP_RS_Stream Stream_v, int Rank, long Timestep,
                                  size_t Offset, size_t Length, void *Buffer, void *DP_TimestepInfo)
{
    RdmaCompletionHandle ret = {0};
    Rdma_RS_Stream RS_Stream = (Rdma_RS_Stream)Stream_v;
    RdmaBufferHandle Info = (RdmaBufferHandle)DP_TimestepInfo;
    RdmaStepLogEntry StepLog;
    RdmaRankReqLog RankLog;
    RdmaBuffer Req;
    int BufferSlot;
    int WRidx;

    Svcs->verbose(RS_Stream->CP_Stream, DPTraceVerbose,
                  "Performing remote read of Writer Rank %d at step %d\n", Rank, Timestep);

    if (Info)
    {
        Svcs->verbose(RS_Stream->CP_Stream, DPTraceVerbose,
                      "Block address is %p, with a key of %d\n", Info->Block, Info->Key);
    }
    else
    {
        Svcs->verbose(RS_Stream->CP_Stream, DPCriticalVerbose, "Timestep info is null\n");
        free(ret);
        return (NULL);
    }

    pthread_mutex_lock(&ts_mutex);
    if (RS_Stream->PreloadPosted)
    {
        RS_Stream->TotalReads++;
        Req = GetRequest(RS_Stream, RS_Stream->PreloadStepLog, Rank, Offset, Length);
        if (Req)
        {
            BufferSlot = Timestep & 1;
            StepLog = RS_Stream->PreloadStepLog;
            RankLog = &StepLog->RankLog[Rank];
            WRidx = Req - RankLog->ReqLog;
            ret = &((RankLog->PreloadHandles[BufferSlot])[WRidx]);
            ret->PreloadBuffer = Req->Handle.Block + (BufferSlot * StepLog->BufferSize);
            ret->Pending++;
            if (ret->Pending == 0)
            {
                // the data has already been preloaded, safe to copy
                memcpy(Buffer, ret->PreloadBuffer, Length);
                RS_Stream->EarlyReads++;
            }
            else if (ret->Pending != 1)
            {
                Svcs->verbose(RS_Stream->CP_Stream, DPCriticalVerbose,
                              "rank %d, wrank %d, entry %d, buffer slot %d, bad "
                              "handle pending value.\n",
                              RS_Stream->Rank, Rank, WRidx, BufferSlot);
            }
        }
        else
        {
            Svcs->verbose(RS_Stream->CP_Stream, DPPerRankVerbose,
                          "read patterns are fixed, but new request to rank %d "
                          "(Offset = %zi, Length = %zi \n",
                          Rank, Offset, Length);
            ret->PreloadBuffer = NULL;
            if (PostRead(Svcs, RS_Stream, Rank, Timestep, Offset, Length, Buffer, Info, &ret) != 0)
            {
                free(ret);
                return (NULL);
            }
        }
    }
    else
    {
        LogRequest(Svcs, RS_Stream, Rank, Timestep, Offset, Length);
        if (PostRead(Svcs, RS_Stream, Rank, Timestep, Offset, Length, Buffer, Info, &ret) != 0)
        {
            free(ret);
            return (NULL);
        }
        ret->PreloadBuffer = NULL;
    }
    pthread_mutex_unlock(&ts_mutex);

    ret->CPStream = RS_Stream;
    ret->Buffer = Buffer;
    ret->Rank = Rank;
    ret->Length = Length;

    return (ret);
}

static void RdmaNotifyConnFailure(CP_Services Svcs, DP_RS_Stream Stream_v, int FailedPeerRank)
{
    /* DP_RS_Stream is the return from InitReader */
    Rdma_RS_Stream Stream = (Rdma_RS_Stream)Stream_v;
    Svcs->verbose(Stream->CP_Stream, DPTraceVerbose,
                  "received notification that writer peer "
                  "%d has failed, failing any pending "
                  "requests\n",
                  FailedPeerRank);
}

/* We still have to handle Pull completions while waiting for push to complete
 */
static int DoPushWait(CP_Services Svcs, Rdma_RS_Stream Stream, RdmaCompletionHandle Handle)
{
    FabricState Fabric = Stream->Fabric;
    RdmaStepLogEntry StepLog = Stream->PreloadStepLog;
    RdmaRankReqLog RankLog;
    RdmaCompletionHandle Handle_t;
    struct fi_cq_data_entry CQEntry = {0};
    int WRank, WRidx;
    int BufferSlot;

    while (Handle->Pending > 0)
    {
        cq_read(Fabric, &CQEntry, Svcs, Stream);
        if (CQEntry.flags & FI_REMOTE_CQ_DATA)
        {
            BufferSlot = CQEntry.data >> 31;
            WRidx = (CQEntry.data >> 20) & 0x3FF;
            WRank = CQEntry.data & 0x0FFFFF;

            Svcs->verbose(Stream->CP_Stream, DPTraceVerbose,
                          "got completion for Rank %d, push request %d.\n", WRank, WRidx);
            RankLog = &StepLog->RankLog[WRank];
            Svcs->verbose(Stream->CP_Stream, DPTraceVerbose,
                          "CQEntry.data = %" PRIu64 ", BufferSlot = %d, WRank = %d, WRidx = %d\n",
                          CQEntry.data, BufferSlot, WRank, WRidx);
            Handle_t = (RdmaCompletionHandle) & ((RankLog->PreloadHandles[BufferSlot])[WRidx]);
            if (Handle_t)
            {
                pthread_mutex_lock(&ts_mutex);
                Handle_t->Pending--;
                if (Handle_t->Pending == 0)
                {
                    // already saw a ReadRemote for this data, safe to copy
                    memcpy(Handle_t->Buffer, CQEntry.buf, CQEntry.len);
                }
                else if (Handle_t->Pending != -1)
                {
                    Svcs->verbose(Stream->CP_Stream, DPCriticalVerbose,
                                  "rank %d, wrank %d, entry %d, buffer slot %d, bad "
                                  "handle pending value.\n",
                                  Stream->Rank, WRank, WRidx, BufferSlot);
                }
                else
                {
                }
                pthread_mutex_unlock(&ts_mutex);
                Stream->PendingReads--;
            }
            else
            {
                Svcs->verbose(Stream->CP_Stream, DPCriticalVerbose,
                              "Got push completion without a known handle...\n");
            }
        }
        else
        {
            Svcs->verbose(Stream->CP_Stream, DPTraceVerbose,
                          "got completion for request with handle %p.\n", CQEntry.op_context);
            Handle_t = (RdmaCompletionHandle)CQEntry.op_context;
            Handle_t->Pending--;
            Stream->PendingReads--;
        }
    }

    if (Handle->LocalMR && Fabric->local_mr_req)
    {
        fi_close((struct fid *)Handle->LocalMR);
    }

    return (1);
}

static int WaitForAnyPull(CP_Services Svcs, Rdma_RS_Stream Stream)
{
    FabricState Fabric = Stream->Fabric;
    RdmaCompletionHandle Handle_t;
    struct fi_cq_data_entry CQEntry = {0};

    cq_read(Fabric, &CQEntry, Svcs, Stream);
    {
        Svcs->verbose(Stream->CP_Stream, DPTraceVerbose,
                      "got completion for request with handle %p (flags %li).\n",
                      CQEntry.op_context, CQEntry.flags);
        Handle_t = (RdmaCompletionHandle)CQEntry.op_context;
        Handle_t->Pending--;
        Stream->PendingReads--;

        // TODO: maybe reuse this memory registration
        if (Fabric->local_mr_req)
        {
            fi_close((struct fid *)Handle_t->LocalMR);
        }
    }
    return 1;
}

static int DoPullWait(CP_Services Svcs, Rdma_RS_Stream Stream, RdmaCompletionHandle Handle)
{
    while (Handle->Pending > 0)
    {
        if (WaitForAnyPull(Svcs, Stream) == 0)
            return 0;
    }
    return (1);
}

/*
 * RdmaWaitForCompletion should return 1 if successful, but 0 if the reads
 * failed for some reason or were aborted by RdmaNotifyConnFailure()
 */
static int RdmaWaitForCompletion(CP_Services Svcs, void *Handle_v)
{
    RdmaCompletionHandle Handle = (RdmaCompletionHandle)Handle_v;
    Rdma_RS_Stream Stream = Handle->CPStream;
    int Ret;

    Svcs->verbose(Stream->CP_Stream, DPTraceVerbose, "Rank %d, %s\n", Stream->Rank, __func__);

    if (Stream->PreloadPosted && Handle->PreloadBuffer)
    {
        Ret = DoPushWait(Svcs, Stream, Handle);
    }
    else
    {
        Ret = DoPullWait(Svcs, Stream, Handle);
    }

    if (Ret == 1)
    {
        Stream->Stats->DataBytesReceived += Handle->Length;
    }

    return Ret;
}

static void RdmaProvideTimestep(CP_Services Svcs, DP_WS_Stream Stream_v, struct _SstData *Data,
                                struct _SstData *LocalMetadata, long Timestep,
                                void **TimestepInfoPtr)
{
    Rdma_WS_Stream Stream = (Rdma_WS_Stream)Stream_v;
    TimestepList Entry = malloc(sizeof(struct _TimestepEntry));
    RdmaBufferHandle Info = malloc(sizeof(struct _RdmaBufferHandle));
    FabricState Fabric = Stream->Fabric;

    Entry->Data = malloc(sizeof(*Data));
    memcpy(Entry->Data, Data, sizeof(*Data));
    Entry->Timestep = Timestep;
    Entry->DP_TimestepInfo = Info;
    Entry->BufferSlot = -1;
    Entry->Desc = NULL;

    sst_fi_mr_reg(Svcs, Stream->CP_Stream, Fabric->domain, Data->block, Data->DataSize,
                  FI_WRITE | FI_REMOTE_READ, 0, 0, 0, &Entry->mr, Fabric->ctx, Fabric->signal,
                  Fabric->info->domain_attr->mr_mode);
    Entry->Key = fi_mr_key(Entry->mr);
    if (Fabric->local_mr_req)
    {
        Entry->Desc = fi_mr_desc(Entry->mr);
    }
    pthread_mutex_lock(&ts_mutex);
    if (Stream->Timesteps)
    {
        Stream->Timesteps->Next = Entry;
    }
    Entry->Prev = Stream->Timesteps;
    Entry->Next = NULL;
    Stream->Timesteps = Entry;
    // Probably doesn't need to be in the lock
    // |
    // ---------------------------------------------------------------------------------------------------
    Info->Key = Entry->Key;
    pthread_mutex_unlock(&ts_mutex);
    Info->Block = (uint8_t *)Data->block;

    Svcs->verbose(Stream->CP_Stream, DPTraceVerbose,
                  "Providing timestep data with block %p and access key %d\n", Info->Block,
                  Info->Key);

    *TimestepInfoPtr = Info;
}

static void RdmaReleaseTimestep(CP_Services Svcs, DP_WS_Stream Stream_v, long Timestep)
{
    Rdma_WS_Stream Stream = (Rdma_WS_Stream)Stream_v;
    TimestepList *List = &Stream->Timesteps;
    TimestepList ReleaseTSL;
    RdmaBufferHandle Info;

    Svcs->verbose(Stream->CP_Stream, DPTraceVerbose, "Releasing timestep %ld\n", Timestep);

    pthread_mutex_lock(&ts_mutex);
    while ((*List) && (*List)->Timestep != Timestep)
    {
        List = &((*List)->Prev);
    }

    if ((*List) == NULL)
    {
        /*
         * Shouldn't ever get here because we should never release a
         * timestep that we don't have.
         */
        Svcs->verbose(Stream->CP_Stream, DPCriticalVerbose,
                      "Failed to release Timestep %ld, not found\n", Timestep);
        assert(0);
    }

    ReleaseTSL = *List;
    *List = ReleaseTSL->Prev;
    pthread_mutex_unlock(&ts_mutex);
    fi_close((struct fid *)ReleaseTSL->mr);
    if (ReleaseTSL->Data)
    {
        free(ReleaseTSL->Data);
    }
    Info = ReleaseTSL->DP_TimestepInfo;
    if (Info)
    {
        free(Info);
    }
    free(ReleaseTSL);
}

static void RdmaDestroyRankReqLog(Rdma_RS_Stream RS_Stream, RdmaRankReqLog RankReqLog)
{
    int i;

    for (i = 0; i < RS_Stream->WriterCohortSize; i++)
    {
        if (RankReqLog[i].ReqLog)
        {
            free(RankReqLog[i].ReqLog);
        }
    }
    free(RankReqLog);
}

static void RdmaDestroyReader(CP_Services Svcs, DP_RS_Stream RS_Stream_v)
{
    Rdma_RS_Stream RS_Stream = (Rdma_RS_Stream)RS_Stream_v;
    RdmaStepLogEntry StepLog = RS_Stream->StepLog;
    RdmaStepLogEntry tStepLog;

    Svcs->verbose(RS_Stream->CP_Stream, DPTraceVerbose, "RDMADestroyReader.\n");
    if (RS_Stream->PreloadStep > -1)
    {
        Svcs->verbose(RS_Stream->CP_Stream, DPSummaryVerbose,
                      "Reader Rank %d: %li early reads of %li total reads (where preload "
                      "was possible.)\n",
                      RS_Stream->Rank, RS_Stream->EarlyReads, RS_Stream->TotalReads);
    }

    Svcs->verbose(RS_Stream->CP_Stream, DPTraceVerbose, "Tearing down RDMA state on reader.\n");
    if (RS_Stream->Fabric)
    {
        fini_fabric(RS_Stream->Fabric, Svcs, RS_Stream->CP_Stream);
    }

    Svcs->verbose(RS_Stream->CP_Stream, DPTraceVerbose, "Working through Step Log\n");
    while (StepLog)
    {
        Svcs->verbose(RS_Stream->CP_Stream, DPTraceVerbose, "Destroy Step \n");
        RdmaDestroyRankReqLog(RS_Stream, StepLog->RankLog);
        tStepLog = StepLog;
        StepLog = StepLog->Next;
        free(tStepLog);
    }

    Svcs->verbose(RS_Stream->CP_Stream, DPTraceVerbose,
                  "Done with Destroy Step in RDMA destroy reader\n");
    free(RS_Stream->WriterContactInfo);
    free(RS_Stream->WriterAddr);
    free(RS_Stream->WriterRoll);
    if (RS_Stream->ContactInfo)
    {
        free(RS_Stream->ContactInfo->Address);
        free(RS_Stream->ContactInfo);
    }
    free(RS_Stream);
}

static void RdmaDestroyWriterPerReader(CP_Services Svcs, DP_WSR_Stream WSR_Stream_v)
{
    Rdma_WSR_Stream WSR_Stream = {0};
    memcpy(&WSR_Stream, &WSR_Stream_v, sizeof(Rdma_WSR_Stream));
    Rdma_WS_Stream WS_Stream = WSR_Stream->WS_Stream;
    RdmaWriterContactInfo WriterContactInfo = {0};

    pthread_mutex_lock(&wsr_mutex);
    for (int i = 0; i < WS_Stream->ReaderCount; i++)
    {
        if (WS_Stream->Readers[i] == WSR_Stream)
        {
            WS_Stream->Readers[i] = WS_Stream->Readers[WS_Stream->ReaderCount - 1];
            break;
        }
    }
    fi_close((struct fid *)WSR_Stream->rrmr);
    if (WSR_Stream->ReaderAddr)
    {
        free(WSR_Stream->ReaderAddr);
    }
    WS_Stream->Readers =
        realloc(WS_Stream->Readers, sizeof(*WSR_Stream) * (WS_Stream->ReaderCount - 1));
    WS_Stream->ReaderCount--;
    pthread_mutex_unlock(&wsr_mutex);

    if (WSR_Stream->WriterContactInfo)
    {
        WriterContactInfo = WSR_Stream->WriterContactInfo;
        free(WriterContactInfo->Address);
    }
    if (WriterContactInfo->ReaderRollHandle.Block)
    {
        free(WriterContactInfo->ReaderRollHandle.Block);
    }
    free(WSR_Stream->WriterContactInfo);

    if (WSR_Stream->ReaderRoll)
    {
        free(WSR_Stream->ReaderRoll);
    }
    free(WSR_Stream);
}

static FMField RdmaReaderContactList[] = {
    {"reader_ID", "integer", sizeof(void *), FMOffset(RdmaReaderContactInfo, RS_Stream)},
    {"Length", "integer", sizeof(int), FMOffset(RdmaReaderContactInfo, Length)},
    {"Address", "integer[Length]", sizeof(char), FMOffset(RdmaReaderContactInfo, Address)},
    {NULL, NULL, 0, 0}};

static FMStructDescRec RdmaReaderContactStructs[] = {
    {"RdmaReaderContactInfo", RdmaReaderContactList, sizeof(struct _RdmaReaderContactInfo), NULL},
    {NULL, NULL, 0, NULL}};

static FMField RdmaBufferHandleList[] = {
    {"Block", "integer", sizeof(void *), FMOffset(RdmaBufferHandle, Block)},
    {"Key", "integer", sizeof(uint64_t), FMOffset(RdmaBufferHandle, Key)},
    {NULL, NULL, 0, 0}};

static FMStructDescRec RdmaBufferHandleStructs[] = {
    {"RdmaBufferHandle", RdmaBufferHandleList, sizeof(struct _RdmaBufferHandle), NULL},
    {NULL, NULL, 0, NULL}};

static void RdmaDestroyWriter(CP_Services Svcs, DP_WS_Stream WS_Stream_v)
{
    Rdma_WS_Stream WS_Stream = (Rdma_WS_Stream)WS_Stream_v;
    long Timestep;
#ifdef SST_HAVE_CRAY_DRC
    uint32_t Credential;

    Credential = WS_Stream->Fabric->credential;
#endif /* SST_HAVE_CRAY_DRC */

    Svcs->verbose(WS_Stream->CP_Stream, DPTraceVerbose,
                  "Releasing reader-specific state for remaining readers.\n");
    while (WS_Stream->ReaderCount > 0)
    {
        RdmaDestroyWriterPerReader(Svcs, WS_Stream->Readers[0]);
    }

    Svcs->verbose(WS_Stream->CP_Stream, DPTraceVerbose, "Releasing remaining timesteps.\n");

    pthread_mutex_lock(&ts_mutex);
    while (WS_Stream->Timesteps)
    {
        Timestep = WS_Stream->Timesteps->Timestep;
        pthread_mutex_unlock(&ts_mutex);
        RdmaReleaseTimestep(Svcs, WS_Stream, Timestep);
        pthread_mutex_lock(&ts_mutex);
    }
    pthread_mutex_unlock(&ts_mutex);

    Svcs->verbose(WS_Stream->CP_Stream, DPTraceDupVerbose, "Tearing down RDMA state on writer.\n");
    if (WS_Stream->Fabric)
    {
        fini_fabric(WS_Stream->Fabric, Svcs, WS_Stream->CP_Stream);
    }

#ifdef SST_HAVE_CRAY_DRC
    if (WS_Stream->Rank == 0)
    {
        drc_release(Credential, 0);
    }
#endif /* SST_HAVE_CRAY_DRC */

    free(WS_Stream->Fabric);
    free(WS_Stream);
}

static FMField RdmaWriterContactList[] = {
    {"writer_ID", "integer", sizeof(void *), FMOffset(RdmaWriterContactInfo, WS_Stream)},
    {"Length", "integer", sizeof(int), FMOffset(RdmaWriterContactInfo, Length)},
    {"Address", "integer[Length]", sizeof(char), FMOffset(RdmaWriterContactInfo, Address)},
    {"ReaderRollHandle", "RdmaBufferHandle", sizeof(struct _RdmaBufferHandle),
     FMOffset(RdmaWriterContactInfo, ReaderRollHandle)},
    {NULL, NULL, 0, 0}};

static FMStructDescRec RdmaWriterContactStructs[] = {
    {"RdmaWriterContactInfo", RdmaWriterContactList, sizeof(struct _RdmaWriterContactInfo), NULL},
    {"RdmaBufferHandle", RdmaBufferHandleList, sizeof(struct _RdmaBufferHandle), NULL},
    {NULL, NULL, 0, NULL}};

static struct _CP_DP_Interface RdmaDPInterface = {0};

/* In RdmaGetPriority, the Rdma DP should do whatever is necessary to test to
 * see if it
 * *can* run, and then return -1 if it cannot run and a value
 * greater than 1 if it can.  Eventually if we have more than one
 * possible RDMA DP, we may need some better scheme, maybe where the
 * "priority" return value represents some desirability measure
 * (like expected bandwidth or something)
 *
 * Returns 10 if a valid RDMA fabric is found, 100 if that fabric matches
 * what is set in the FABRIC_IFACE environment variable.
 *
 */
static int RdmaGetPriority(CP_Services Svcs, void *CP_Stream, struct _SstParams *Params)
{
    struct fi_info *hints, *info, *originfo;
    char const *ifname;
    char *forkunsafe;
    int Ret = -1;

    hints = fi_allocinfo();
    hints->caps =
        FI_MSG | FI_SEND | FI_RECV | FI_REMOTE_READ | FI_REMOTE_WRITE | FI_RMA | FI_READ | FI_WRITE;
    hints->mode =
        FI_CONTEXT | ADIOS_FI_LOCAL_MR | FI_CONTEXT2 | FI_MSG_PREFIX | FI_ASYNC_IOV | FI_RX_CQ_DATA;
    hints->ep_attr->type = FI_EP_RDM;

    char const *vni_env_str = getenv("SLINGSHOT_VNIS");

#ifdef SST_HAVE_CRAY_CXI
    if (!vni_env_str)
    {
        static int warned_no_vni = 0;
        if (!warned_no_vni)
        {
            warned_no_vni = 1;
            Svcs->verbose(
                CP_Stream, DPCriticalVerbose,
                "WARNING: SST RDMA DataPlane: this build supports Cray CXI/Slingshot, but "
                "SLINGSHOT_VNIS is not set in this process's environment.  On HPE Cray EX "
                "systems (Perlmutter, Frontier) Slingshot VNIs are allocated by the launcher; "
                "if you intended to use RDMA, ensure the job was launched via "
                "'srun --network=...vni...' (e.g. job_vni,single_node_vni) rather than directly "
                "on a login node or without the --network flag.  Declining RDMA DP priority; "
                "SST will fall back to another DataPlane (typically evpath/sockets), which on "
                "this machine will not use Slingshot RDMA.\n");
        }
        fi_freeinfo(hints);
        return -1;
    }
#endif

    uint32_t fi_version;
    if (vni_env_str)
    {
        // try fishing for the CXI provider
        Svcs->verbose(CP_Stream, DPTraceDupVerbose,
                      "RDMA Dataplane trying to check for an available CXI "
                      "provider since environment variable SLINGSHOT_VNIS is "
                      "defined (value: '%s').\n",
                      vni_env_str);
        fi_version = FI_VERSION(1, 11);

        hints->domain_attr->mr_mode = FI_MR_ENDPOINT;
        hints->domain_attr->control_progress = FI_PROGRESS_MANUAL;
        // data progress unspecified, both are fine
        // hints->domain_attr->data_progress = FI_PROGRESS_MANUAL;
    }
    else
    {
        /*
         * Oct 23, 2025 - eisen@cc.gatech.edu
         *
         * For non-CXI providers, we are currently relying upon
         * libfabric version 1.5 behavior, which includes using macros
         * like FI_MR_BASIC and FI_LOCAL_MR that are deprecated in
         * libfabric 2.x.  However, at the time of this writing, those
         * bitpositions are still examined in some libfabric
         * providers, so we use our own macros (without the deprecated
         * spec) to avoid compiler warnings.  At some point when these
         * macros are no longer used in any supported provider this
         * can be removed and cleaned up. Of the supported providers
         * "gni" has disappeared from libfabric 2.x.  "cxi" support is
         * newly written and shouldn't require these macros.  "psm2"
         * still references those bit positions, but those machines
         * may be disappearing.
         */
        Svcs->verbose(CP_Stream, DPTraceDupVerbose,
                      "RDMA Dataplane trying to check for an available non-CXI "
                      "provider since environment variable SLINGSHOT_VNIS is "
                      "not defined.\n");

        fi_version = FI_VERSION(1, 5);

        hints->domain_attr->mr_mode = ADIOS_FI_MR_BASIC;
        hints->domain_attr->control_progress = FI_PROGRESS_AUTO;
        // data progress unspecified, both are fine
        // hints->domain_attr->data_progress = FI_PROGRESS_AUTO;
    }

    ifname = get_preferred_domain(Params);

    char const *provider_name = NULL;
    if ((provider_name = getenv("FABRIC_PROVIDER")))
    {
        size_t len = strlen(provider_name);
        hints->fabric_attr->prov_name = malloc(len + 1);
        memcpy(hints->fabric_attr->prov_name, provider_name, len + 1);
    }

    forkunsafe = getenv("FI_FORK_UNSAFE");
    if (!forkunsafe)
    {
        putenv("FI_FORK_UNSAFE=Yes");
    }

    pthread_mutex_lock(&fabric_mutex);
    fi_getinfo(fi_version, NULL, NULL, 0, hints, &info);
    pthread_mutex_unlock(&fabric_mutex);
    fi_freeinfo(hints);

    if (!info)
    {
        Svcs->verbose(CP_Stream, DPTraceDupVerbose,
                      "RDMA Dataplane could not find any viable fabrics.\n");
    }

    originfo = info;

    while (info)
    {
        char *prov_name, *domain_name;

        prov_name = info->fabric_attr->prov_name;
        domain_name = info->domain_attr->name;
        Svcs->verbose(CP_Stream, DPTraceDupVerbose,
                      "[RdmaGetPriority] Seeing and evaluating fabric with "
                      "provider: '%s', domain: '%s'\n",
                      prov_name, domain_name);
        if (ifname && strcmp(ifname, domain_name) == 0)
        {
            Svcs->verbose(CP_Stream, DPTraceDupVerbose,
                          "RDMA Dataplane found the requested "
                          "interface %s, provider type %s.\n",
                          ifname, prov_name);
            Ret = 100;
            break;
        }
        if ((strstr(prov_name, "verbs") && info->src_addr) || strstr(prov_name, "gni") ||
            strstr(prov_name, "psm2") || strstr(prov_name, "cxi"))
        {

            Svcs->verbose(CP_Stream, DPTraceDupVerbose,
                          "RDMA Dataplane sees interface %s, "
                          "provider type %s, which should work.\n",
                          domain_name, prov_name);
            Ret = 10;
        }
        info = info->next;
    }

    if (Ret == -1)
    {
        Svcs->verbose(CP_Stream, DPTraceDupVerbose,
                      "RDMA Dataplane could not find an RDMA-compatible fabric.\n");
    }

    if (originfo)
    {
        fi_freeinfo(originfo);
    }

    Svcs->verbose(CP_Stream, DPTraceDupVerbose,
                  "RDMA Dataplane evaluating viability, returning priority %d\n", Ret);
    return Ret;
}

/* If RdmaGetPriority has allocated resources or initialized something
 *  that needs to be cleaned up, RdmaUnGetPriority should undo that
 * operation.
 */
static void RdmaUnGetPriority(CP_Services Svcs, void *CP_Stream)
{
    Svcs->verbose(CP_Stream, DPTraceDupVerbose, "RDMA Dataplane unloading\n");
}

static void PushData(CP_Services Svcs, Rdma_WSR_Stream Stream, TimestepList Step, int BufferSlot)
{
    Rdma_WS_Stream WS_Stream = Stream->WS_Stream;
    FabricState Fabric = WS_Stream->Fabric;
    RdmaRankReqLog RankReq = Stream->PreloadReq;
    RdmaBuffer Req, ReaderRoll, RollBuffer;
    uint8_t *StepBuffer;
    int i, rc;

    StepBuffer = (uint8_t *)Step->Data->block;
    ReaderRoll = (RdmaBuffer)Stream->ReaderRoll->Handle.Block;

    Step->OutstandingWrites = 0;
    while (RankReq)
    {
        RollBuffer = &ReaderRoll[RankReq->Rank];
        for (i = 0; i < RankReq->Entries; i++)
        {
            // TODO: this can only handle 4096 requests per reader rank. Fix.
            uint64_t Data = ((uint64_t)i << 20) | WS_Stream->Rank;
            Data |= BufferSlot << 31;
            Data &= 0xFFFFFFFF;
            Svcs->verbose(WS_Stream->CP_Stream, DPTraceVerbose,
                          "Sending Data = %" PRIu64 " ; BufferSlot = %d, Rank = %d, Entry = %d\n",
                          Data, BufferSlot, WS_Stream->Rank, i);
            Req = &RankReq->ReqLog[i];
            do
            {
                rc = fi_writedata(Fabric->signal, StepBuffer + Req->Offset, Req->BufferLen,
                                  Step->Desc, Data, Stream->ReaderAddr[RankReq->Rank],
                                  /*
                                   * If mr_virt_addr is zero, we need just the offset,
                                   * otherwise we need the remote virtual address composed by
                                   * base pointer + offset.
                                   */
                                  Fabric->mr_virt_addr * (uint64_t)Req->Handle.Block +
                                      (BufferSlot * RankReq->PreloadBufferSize),
                                  RollBuffer->Offset, (void *)(Step->Timestep));
            } while (rc == -EAGAIN);
            if (rc != 0)
            {
                Svcs->verbose(WS_Stream->CP_Stream, DPCriticalVerbose,
                              "fi_read failed with code %d.\n", rc);
            }
        }
        Step->OutstandingWrites += RankReq->Entries;
        RankReq = RankReq->next;
    }
}

static void RdmaReaderRegisterTimestep(CP_Services Svcs, DP_WSR_Stream WSRStream_v, long Timestep,
                                       SstPreloadModeType PreloadMode)
{
    Rdma_WSR_Stream WSR_Stream = (Rdma_WSR_Stream)WSRStream_v;
    Rdma_WS_Stream WS_Stream = WSR_Stream->WS_Stream;
    TimestepList Step;

    if (PreloadMode == SstPreloadLearned && WS_Stream->DefLocked < 0)
    {
        WS_Stream->DefLocked = Timestep;
        if (WSR_Stream->SelectLocked >= 0)
        {
            Svcs->verbose(WS_Stream->CP_Stream, DPTraceVerbose, "enabling preload.\n");
            WSR_Stream->Preload = 1;
        }
    }

    Step = GetStep(WS_Stream, Timestep);
    pthread_mutex_lock(&ts_mutex);
    if (WSR_Stream->SelectionPulled && WSR_Stream->PreloadUsed[Step->Timestep & 1] == 0)
    {
        PushData(Svcs, WSR_Stream, Step, Step->Timestep & 1);
        WSR_Stream->PreloadUsed[Step->Timestep & 1] = 1;
        Step->BufferSlot = Step->Timestep & 1;
    }
    pthread_mutex_unlock(&ts_mutex);
}

static void PostPreload(CP_Services Svcs, Rdma_RS_Stream Stream, long Timestep)
{
    RdmaStepLogEntry StepLog;
    FabricState Fabric = Stream->Fabric;
    RdmaBuffer PreloadBuffer = &Stream->PreloadBuffer;
    RdmaRankReqLog RankLog;
    RdmaBuffer SendBuffer;
    struct fid_mr *sbmr = NULL;
    void *sbdesc = NULL;
    size_t SBSize;
    RdmaBuffer ReqLog;
    uint64_t PreloadKey;
    uint8_t *RawPLBuffer;
    int WRidx = 0;
    uint64_t RollDest;
    struct fi_cq_data_entry CQEntry = {0};
    uint8_t *RecvBuffer;
    RdmaBuffer CQBuffer;
    size_t RBLen;
    uint64_t *BLenHolder;
    int rc;
    int i, j;

    Svcs->verbose(Stream->CP_Stream, DPTraceVerbose, "rank %d: %s\n", Stream->Rank, __func__);

    StepLog = Stream->StepLog;
    while (StepLog)
    {
        if (StepLog->Timestep == Timestep)
        {
            break;
        }
        StepLog = StepLog->Next;
    }
    if (!StepLog)
    {
        Svcs->verbose(Stream->CP_Stream, DPCriticalVerbose,
                      "trying to post preload data for a "
                      "timestep with no access history.");
        return;
    }

    Stream->PreloadStepLog = StepLog;

    PreloadBuffer->BufferLen = 2 * StepLog->BufferSize;
    PreloadBuffer->Handle.Block = malloc(PreloadBuffer->BufferLen);
    sst_fi_mr_reg(Svcs, Stream->CP_Stream, Fabric->domain, PreloadBuffer->Handle.Block,
                  PreloadBuffer->BufferLen, FI_REMOTE_WRITE, 0, 0, 0, &Stream->pbmr, Fabric->ctx,
                  Fabric->signal, Fabric->info->domain_attr->mr_mode);
    PreloadKey = fi_mr_key(Stream->pbmr);

    SBSize = sizeof(*SendBuffer) * StepLog->WRanks;
    SendBuffer = malloc(SBSize);
    if (Fabric->local_mr_req)
    {
        sst_fi_mr_reg(Svcs, Stream->CP_Stream, Fabric->domain, SendBuffer, SBSize, FI_WRITE, 0, 0,
                      0, &sbmr, Fabric->ctx, Fabric->signal, Fabric->info->domain_attr->mr_mode);
        sbdesc = fi_mr_desc(sbmr);
    }

    if (Fabric->rx_cq_data)
    {
        RBLen = 2 * StepLog->Entries * DP_DATA_RECV_SIZE;
        Stream->RecvDataBuffer = malloc(RBLen);
        sst_fi_mr_reg(Svcs, Stream->CP_Stream, Fabric->domain, Stream->RecvDataBuffer, RBLen,
                      FI_RECV, 0, 0, 0, &Stream->rbmr, Fabric->ctx, Fabric->signal,
                      Fabric->info->domain_attr->mr_mode);
        Stream->rbdesc = fi_mr_desc(Stream->rbmr);
        RecvBuffer = (uint8_t *)Stream->RecvDataBuffer;
        for (i = 0; i < 2 * StepLog->Entries; i++)
        {
            rc = fi_recv(Fabric->signal, RecvBuffer, DP_DATA_RECV_SIZE, Stream->rbdesc,
                         FI_ADDR_UNSPEC, Fabric->ctx);
            if (rc)
            {
                Svcs->verbose(Stream->CP_Stream, DPCriticalVerbose, "Rank %d, fi_recv failed.\n",
                              Stream->Rank);
            }
            RecvBuffer += DP_DATA_RECV_SIZE;
        }
    }

    RawPLBuffer = PreloadBuffer->Handle.Block;
    for (i = 0; i < Stream->WriterCohortSize; i++)
    {
        RankLog = &StepLog->RankLog[i];
        if (RankLog->Entries > 0)
        {
            RankLog->Buffer = (void *)RawPLBuffer;
            sst_fi_mr_reg(Svcs, Stream->CP_Stream, Fabric->domain, RankLog->ReqLog,
                          (sizeof(struct _RdmaBuffer) * RankLog->Entries) + sizeof(uint64_t),
                          FI_REMOTE_READ, 0, 0, 0, &RankLog->preqbmr, Fabric->ctx, Fabric->signal,
                          Fabric->info->domain_attr->mr_mode);
            for (j = 0; j < RankLog->Entries; j++)
            {
                ReqLog = &RankLog->ReqLog[j];
                ReqLog->Handle.Block = RawPLBuffer;
                ReqLog->Handle.Key = PreloadKey;
                RawPLBuffer += ReqLog->BufferLen;
            }
            /* We always allocate and extra sizeof(uint64_t) in the ReqLog. We
             * use this to make the size of the Preload Buffer available to each
             * writer. */
            BLenHolder = (uint64_t *)(&RankLog->ReqLog[RankLog->Entries]);
            *BLenHolder = StepLog->BufferSize;

            SendBuffer[WRidx].BufferLen =
                (RankLog->Entries * sizeof(struct _RdmaBuffer)) + sizeof(uint64_t);
            SendBuffer[WRidx].Offset = (uint64_t)PreloadKey;
            SendBuffer[WRidx].Handle.Block = (void *)RankLog->ReqLog;
            SendBuffer[WRidx].Handle.Key = fi_mr_key(RankLog->preqbmr);
            /*
             * If mr_virt_addr is zero, we need just the offset,
             * otherwise we need the remote virtual address composed by
             * base pointer + offset.
             */
            RollDest = Fabric->mr_virt_addr * (uint64_t)Stream->WriterRoll[i].Block +
                       (sizeof(struct _RdmaBuffer) * Stream->Rank);
            guard_fi_return((int)fi_write(Fabric->signal, &SendBuffer[WRidx],
                                          sizeof(struct _RdmaBuffer), sbdesc, Stream->WriterAddr[i],
                                          RollDest, Stream->WriterRoll[i].Key, &SendBuffer[WRidx]),
                            Svcs, Stream->CP_Stream, "[PostPreload] fi_write failed with:");
            RankLog->PreloadHandles = malloc(sizeof(void *) * 2);
            RankLog->PreloadHandles[0] =
                calloc(sizeof(struct _RdmaCompletionHandle), RankLog->Entries);
            RankLog->PreloadHandles[1] =
                calloc(sizeof(struct _RdmaCompletionHandle), RankLog->Entries);
            WRidx++;
        }
    }

    while (WRidx > 0)
    {
        cq_read(Fabric, &CQEntry, Svcs, Stream);
        CQBuffer = CQEntry.op_context;
        if (CQBuffer >= SendBuffer && CQBuffer < (SendBuffer + StepLog->WRanks))
        {
            WRidx--;
        }
        else
        {
            Svcs->verbose(Stream->CP_Stream, DPCriticalVerbose,
                          "got unexpected completion while posting preload "
                          "pattern. This is probably an error.\n");
        }
    }

    if (Fabric->local_mr_req)
    {
        fi_close((struct fid *)sbmr);
    }
    free(SendBuffer);
}

static void RdmaTimestepArrived(CP_Services Svcs, DP_RS_Stream Stream_v, long Timestep,
                                SstPreloadModeType PreloadMode)
{
    Rdma_RS_Stream Stream = (Rdma_RS_Stream)Stream_v;

    Svcs->verbose(Stream->CP_Stream, DPTraceVerbose, "%s with Timestep = %li, PreloadMode = %d\n",
                  __func__, Timestep, PreloadMode);
    if (PreloadMode == SstPreloadLearned && Stream->PreloadStep == -1)
    {
        if (Stream->PreloadAvail)
        {
            Stream->PreloadStep = Timestep;
            if (Stream->Rank == 0)
            {
                Svcs->verbose(Stream->CP_Stream, DPSummaryVerbose, "write pattern is locked.\n");
            }
        }
        else if (Stream->Rank == 0)
        {
            Svcs->verbose(Stream->CP_Stream, DPSummaryVerbose,
                          "RDMA dataplane is ignoring a write pattern lock notification "
                          "because preloading is disabled.\n");
        }
    }
}

static void RdmaReaderReleaseTimestep(CP_Services Svcs, DP_RS_Stream Stream_v, long Timestep)
{
    Rdma_RS_Stream Stream = (Rdma_RS_Stream)Stream_v;

    pthread_mutex_lock(&ts_mutex);
    if (Stream->PreloadStep > -1 && Timestep >= Stream->PreloadStep && !Stream->PreloadPosted)
    {
        // TODO: Destroy all StepLog entries other than the one used for Preload
        PostPreload(Svcs, Stream, Timestep);
        Stream->PreloadPosted = 1;
    }
    pthread_mutex_unlock(&ts_mutex);

    // This might be be a good spot to flush the Step list if we aren't doing
    // preload (yet.)
}

static void PullSelection(CP_Services Svcs, Rdma_WSR_Stream Stream)
{
    Rdma_WS_Stream WS_Stream = Stream->WS_Stream;
    FabricState Fabric = WS_Stream->Fabric;
    RdmaBuffer ReaderRoll = (RdmaBuffer)Stream->ReaderRoll->Handle.Block;
    struct _RdmaBuffer ReqBuffer = {{0}};
    struct fi_cq_data_entry CQEntry = {0};
    struct fid_mr *rrmr = NULL;
    void *rrdesc = NULL;
    RdmaRankReqLog *RankReq_p = &Stream->PreloadReq;
    RdmaRankReqLog RankReq, CQRankReq;
    RdmaBuffer CQReqLog;
    uint8_t *ReadBuffer;
    int i;

    for (i = 0; i < Stream->ReaderCohortSize; i++)
    {
        if (ReaderRoll[i].BufferLen > 0)
        {
            RankReq = malloc(sizeof(struct _RdmaRankReqLog));
            RankReq->Entries = (ReaderRoll[i].BufferLen - sizeof(uint64_t)) /
                               sizeof(struct _RdmaBuffer); // piggyback the RecvCounter address
            RankReq->ReqLog = malloc(ReaderRoll[i].BufferLen);
            RankReq->BufferSize = ReaderRoll[i].BufferLen;
            RankReq->next = NULL;
            RankReq->Rank = i;
            *RankReq_p = RankReq;
            RankReq_p = &RankReq->next;
            ReqBuffer.BufferLen += ReaderRoll[i].BufferLen;
        }
    }

    ReqBuffer.Handle.Block = ReadBuffer = malloc(ReqBuffer.BufferLen);
    if (Fabric->local_mr_req)
    {
        sst_fi_mr_reg(Svcs, WS_Stream->CP_Stream, Fabric->domain, ReqBuffer.Handle.Block,
                      ReqBuffer.BufferLen, FI_READ, 0, 0, 0, &rrmr, Fabric->ctx, Fabric->signal,
                      Fabric->info->domain_attr->mr_mode);
        rrdesc = fi_mr_desc(rrmr);
    }

    for (RankReq = Stream->PreloadReq; RankReq; RankReq = RankReq->next)
    {
        RankReq->ReqLog = (RdmaBuffer)ReadBuffer;
        guard_fi_return(
            (int)fi_read(Fabric->signal, RankReq->ReqLog, RankReq->BufferSize, rrdesc,
                         Stream->ReaderAddr[RankReq->Rank],
                         /*
                          * If mr_virt_addr is 0, then this is a simple
                          * null-pointer, indicating no offset. Otherwise, we
                          * need the remote virtual memory read address.
                          */
                         Fabric->mr_virt_addr * (uint64_t)ReaderRoll[RankReq->Rank].Handle.Block,
                         ReaderRoll[RankReq->Rank].Handle.Key, RankReq),
            Svcs, WS_Stream->CP_Stream, "[PullSelection] fi_read() failed with:");
        ReadBuffer += RankReq->BufferSize;
    }

    RankReq = Stream->PreloadReq;
    while (RankReq)
    {
        cq_read(Fabric, &CQEntry, Svcs, Stream);
        CQRankReq = CQEntry.op_context;
        if (CQEntry.flags & FI_READ)
        {
            CQReqLog = CQRankReq->ReqLog;
            CQRankReq->PreloadBufferSize = *((uint64_t *)&CQReqLog[CQRankReq->Entries]);
            RankReq = RankReq->next;
        }
        else
        {
            Svcs->verbose(WS_Stream->CP_Stream, DPCriticalVerbose,
                          "got unexpected completion while fetching preload patterns."
                          " This is probably an error.\n");
        }
    }

    if (Fabric->local_mr_req)
    {
        fi_close((struct fid *)rrmr);
    }
}

static void CompletePush(CP_Services Svcs, Rdma_WSR_Stream Stream, TimestepList Step)
{
    Rdma_WS_Stream WS_Stream = Stream->WS_Stream;
    FabricState Fabric = WS_Stream->Fabric;
    TimestepList CQStep;
    struct fi_cq_data_entry CQEntry = {0};
    long CQTimestep;

    while (Step->OutstandingWrites > 0)
    {
        cq_read(Fabric, &CQEntry, Svcs, Stream);
        if (CQEntry.flags & FI_WRITE)
        {
            CQTimestep = (long)CQEntry.op_context;
            if (CQTimestep == Step->Timestep)
            {
                CQStep = Step;
            }
            else
            {
                Svcs->verbose(WS_Stream->CP_Stream, DPCriticalVerbose,
                              "while completing step %d, saw completion notice "
                              "for step %d.\n",
                              Step->Timestep, CQTimestep);

                CQStep = GetStep(WS_Stream, CQTimestep);

                if (!CQStep)
                {
                    Svcs->verbose(WS_Stream->CP_Stream, DPCriticalVerbose,
                                  "received completion for step %d, which we "
                                  "don't know about.\n",
                                  CQTimestep);
                }
            }
            CQStep->OutstandingWrites--;
        }
        else
        {
            Svcs->verbose(WS_Stream->CP_Stream, DPCriticalVerbose,
                          "while waiting for push to complete, saw an unknown "
                          "completion. This is probably an error.\n");
        }
    }
}

static void RdmaReleaseTimestepPerReader(CP_Services Svcs, DP_WSR_Stream Stream_v, long Timestep)
{
    Rdma_WSR_Stream Stream = (Rdma_WSR_Stream)Stream_v;
    Rdma_WS_Stream WS_Stream = Stream->WS_Stream;
    TimestepList Step = GetStep(WS_Stream, Timestep);

    if (!Step)
    {
        return;
    }

    if (Stream->Preload)
    {
        if (Stream->SelectionPulled)
        {
            // Make sure all writes for this timestep have completed
            CompletePush(Svcs, Stream, Step);
            // If data have been provided for the next timestep, push it
            pthread_mutex_lock(&ts_mutex);
            Stream->PreloadUsed[Step->Timestep & 1] = 0;
            for (Step = Step->Next; Step; Step = Step->Next)
            {
                if (Step->BufferSlot == -1)
                {
                    if (Stream->PreloadUsed[Step->Timestep & 1] == 1)
                    {
                        Svcs->verbose(WS_Stream->CP_Stream, DPPerStepVerbose,
                                      "rank %d, RX preload buffers full, deferring"
                                      " preload of step %li.\n",
                                      WS_Stream->Rank, Step->Timestep);
                    }
                    else
                    {
                        PushData(Svcs, Stream, Step, Step->Timestep & 1);
                        Stream->PreloadUsed[Step->Timestep & 1] = 1;
                        Step->BufferSlot = Step->Timestep & 1;
                    }
                    break;
                }
            }
            pthread_mutex_unlock(&ts_mutex);
        }
        else
        {
            PullSelection(Svcs, Stream);
            Stream->PreloadUsed[0] = Stream->PreloadUsed[1] = 0;
            Stream->SelectionPulled = 1;

            pthread_mutex_lock(&ts_mutex);
            Step = Step->Next;
            while (Step && Stream->PreloadUsed[Step->Timestep & 1] == 0)
            {
                PushData(Svcs, Stream, Step, Step->Timestep & 1);
                Stream->PreloadUsed[Step->Timestep & 1] = 1;
                Step->BufferSlot = Step->Timestep & 1;
                Step = Step->Next;
            }
            pthread_mutex_unlock(&ts_mutex);
        }
    }
}

extern NO_SANITIZE_THREAD CP_DP_Interface LoadRdmaDP()
{
    RdmaDPInterface.DPName = "rdma";
    RdmaDPInterface.ReaderContactFormats = RdmaReaderContactStructs;
    RdmaDPInterface.WriterContactFormats = RdmaWriterContactStructs;
    RdmaDPInterface.TimestepInfoFormats = RdmaBufferHandleStructs;
    RdmaDPInterface.initReader = RdmaInitReader;
    RdmaDPInterface.initWriter = RdmaInitWriter;
    RdmaDPInterface.initWriterPerReader = RdmaInitWriterPerReader;
    RdmaDPInterface.provideWriterDataToReader = RdmaProvideWriterDataToReader;
    RdmaDPInterface.connectWriterPerReader = NULL;
    RdmaDPInterface.readRemoteMemory = (CP_DP_ReadRemoteMemoryFunc)RdmaReadRemoteMemory;
    RdmaDPInterface.waitForCompletion = RdmaWaitForCompletion;
    RdmaDPInterface.notifyConnFailure = RdmaNotifyConnFailure;
    RdmaDPInterface.provideTimestep = (CP_DP_ProvideTimestepFunc)RdmaProvideTimestep;
    RdmaDPInterface.readerRegisterTimestep =
        (CP_DP_PerReaderTimestepRegFunc)RdmaReaderRegisterTimestep;
    RdmaDPInterface.releaseTimestep = (CP_DP_ReleaseTimestepFunc)RdmaReleaseTimestep;
    RdmaDPInterface.readerReleaseTimestep =
        (CP_DP_PerReaderReleaseTimestepFunc)RdmaReleaseTimestepPerReader;
    RdmaDPInterface.WSRreadPatternLocked = (CP_DP_WSR_ReadPatternLockedFunc)RdmaReadPatternLocked;
    RdmaDPInterface.RSreadPatternLocked = (CP_DP_WSR_ReadPatternLockedFunc)RdmaWritePatternLocked;
    RdmaDPInterface.RSReleaseTimestep = (CP_DP_RSReleaseTimestepFunc)RdmaReaderReleaseTimestep;
    RdmaDPInterface.timestepArrived = (CP_DP_ReaderTimestepArrivalFunc)RdmaTimestepArrived;
    RdmaDPInterface.destroyReader = RdmaDestroyReader;
    RdmaDPInterface.destroyWriter = RdmaDestroyWriter;
    RdmaDPInterface.destroyWriterPerReader = NULL; // unused at CP level RdmaDestroyWriterPerReader;
    RdmaDPInterface.getPriority = RdmaGetPriority;
    RdmaDPInterface.unGetPriority = RdmaUnGetPriority;
    return &RdmaDPInterface;
}
