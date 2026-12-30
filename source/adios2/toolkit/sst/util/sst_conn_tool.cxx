/*
 * SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
  SST connection tool.


Run without parameters:  Listen mode

Say what listen parameters are in use (get from SST, directly from listen
output). Write connection file.  Wait for file open.


Run with -c parameter
Look for connection info. say what connection parameters are read and being
tried.  Say if connection succeeds, fails or times out.

Run with -d parameter
Look for connection info. say what connection parameters are read and being
tried.  Say if connection succeeds, fails or times out.


SST info mode:
What interfaces are available.   What IP addresses are associated with each.  if
a hostname is identified using gethostname and getdomainname and it translates
to any interfaces.
*/

#ifdef _MSC_VER
#include "win_interface.h"
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif
#include <CLI/CLI.hpp>
#include <assert.h>
#include <atl.h>
#include <ctype.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef HAVE_SYS_SOCKIO_H
#include <sys/sockio.h>
#endif

#include "adios2/common/ADIOSConfig.h"
#include <atl.h>
#include <evpath.h>

#include "sst.h"
#include "sst_comm_fwd.h"

extern "C" {
#include "cp_internal.h"
}

#if ADIOS2_USE_MPI
#include "adios2/helper/adiosCommMPI.h"
static adios2::helper::Comm CommWorld = adios2::helper::CommWithMPI(MPI_COMM_WORLD);
#else
#include "adios2/helper/adiosCommDummy.h"
static adios2::helper::Comm CommWorld = adios2::helper::CommDummy();
#endif

extern "C" {
SMPI_Comm SMPI_COMM_WORLD = &CommWorld;

int SMPI_Init(int *argc, char ***argv)
{
#if ADIOS2_USE_MPI
    return MPI_Init(argc, argv);
#else
    static_cast<void>(argc);
    static_cast<void>(argv);
    return 0;
#endif
}
}

static atom_t TRANSPORT = -1;
static atom_t IP_PORT = -1;
/* static atom_t IP_HOSTNAME = -1; */
static atom_t IP_ADDR = -1;

void displayHelp()
{
    fprintf(stderr, "sst_conn_tool - Diagnostics for ADIOS2/SST connections\n\n");
    fprintf(stderr, "Usage:  sst_conn_tool { -l | -c } [options]\n");
    fprintf(stderr, "  -l,--listen  Display connection parameters and wait for "
                    "an SST connection (default)\n");
    fprintf(stderr, "  -c,--connect Attempt a connection to an already-running "
                    "instance of sst_conn_tool\n");
    fprintf(stderr, "\nOptions:\n");
    fprintf(stderr, "  -i,--info    Display additional networking information "
                    "for this host\n");
    fprintf(stderr, "  -f,--file    Use file-based contact info sharing "
                    "(default), SST contact file created in the current "
                    "directory\n");
    fprintf(stderr, "  -s,--screen  Use screen-based contact info sharing, SST "
                    "contact info displayed/entered via terminal\n");
    fprintf(stderr, "  -h,--help    Display this message\n\n");
}

static const char *envHelp = "\tThe following environment variables can impact ADIOS2_IP_CONFIG "
                             "operation:\n"
                             "\t\tADIOS2_IP  		-  Publish the specified IP address "
                             "for "
                             "contact\n"
                             "\t\tADIOS2_HOSTNAME  	-  Publish the specified hostname for contact\n"
                             "\t\tADIOS2_USE_HOSTNAME 	-  Publish a hostname preferentially "
                             "over IP "
                             "address\n"
                             "\t\tADIOS2_INTERFACE  	-  Use the IP address associated with the "
                             "specified network interface\n"
                             "\t\tADIOS2_PORT_RANGE  	-  Use a port within the specified "
                             "range \"low:high\",\n"
                             "\t\t                 	   or specify \"any\" to let the OS "
                             "choose\n";

static void do_listen();
static void do_connect();

static void init_atoms()
{
    TRANSPORT = attr_atom_from_string("CM_TRANSPORT");
    /* IP_HOSTNAME = attr_atom_from_string("IP_HOST"); */
    IP_PORT = attr_atom_from_string("IP_PORT");
    IP_ADDR = attr_atom_from_string("IP_ADDR");
}

static int info = 0;
static int file = 0;
static int screen = 0;

int main(int argc, char **argv)
{
    int help = 0;
    int connect = 0, listen = 0;
    CLI::App app;
    app.set_help_flag();
    app.add_flag("-h,--help", help);
    app.add_flag("-l,--listen", listen);
    app.add_flag("-c,--connect", connect);
    app.add_flag("-i,--info", info);
    app.add_flag("-f,--file", file);
    app.add_flag("-s,--screen", screen);
    try
    {
        app.parse(argc, argv);
    }
    catch (const CLI::ParseError &e)
    {
        fprintf(stderr, "%s\n\n", e.what());
        displayHelp();
        return 1;
    }
    if (help)
    {
        displayHelp();
        return 1;
    }
    if (listen + connect > 1)
    {
        fprintf(stderr, "Only one of --listen or --connect can be specified\n\n");
        displayHelp();
        return 1;
    }
    if (file + screen > 1)
    {
        fprintf(stderr, "Only one of --screen or --file can be specified\n\n");
        displayHelp();
        return 1;
    }
    SMPI_Init(&argc, &argv);
    init_atoms();
    if (connect)
    {
        do_connect();
    }
    else
    {
        do_listen();
    }
}

static void DecodeAttrList(const char *attrs, char **in_transport, char **in_ip, char **in_hostname,
                           int *in_port)
{
    attr_list listen_info = attr_list_from_string(attrs);
    char *transport = NULL;
    get_string_attr(listen_info, TRANSPORT, &transport);
    if (transport == NULL)
    {
        /* must be sockets */
        struct in_addr addr;
        int ip = -1, port = -1;
        get_int_attr(listen_info, IP_PORT, &port);
        get_int_attr(listen_info, IP_ADDR, &ip);
        addr.s_addr = htonl(ip);

        if (in_ip)
            *in_ip = strdup(inet_ntoa(addr));
        if (in_port)
            *in_port = port;
    }
    else
    {
        dump_attr_list(listen_info);
    }
    if (in_transport && transport)
        *in_transport = strdup(transport);
    free_attr_list(listen_info);
}

static void ConnToolCallback(int dataID, const char *attrs, const char *data)
{
    char *IP = NULL, *transport = NULL, *hostname = NULL;
    int port = -1;
    DecodeAttrList(attrs, &transport, &IP, &hostname, &port);
    if (info && data)
    {
        printf("\n%s\n %s", data, envHelp);
    }
    if (dataID == 0)
    {
        /* writer-side, prior to connection, giving info on listener network
         * parameters */
        if (!transport)
        {
            printf("\n\tSst writer is listening for TCP/IP connection at IP "
                   "%s, port %d\n\n",
                   IP, port);
        }
        else
        {
            printf("\n\tWarning, unknown control network transport operating\n");
        }
        printf("\tSst connection tool waiting for connection...\n\n");
    }
    else if (dataID == 1)
    {
        /* reader-side, prior to connection, giving info on listener network
         * parameters */
        if (!transport)
        {
            printf("\n\tSst reader at IP %s, listen TCP/IP port %d\n\n", IP, port);
        }
        else
        {
            printf("\n\tWarning, unknown control network transport operating\n");
        }
    }
    else if (dataID == 2)
    {
        if (!transport)
        {
            printf("\n\tAttempting TCP/IP connection to writer at IP %s, port "
                   "%d\n\n",
                   IP, port);
        }
        else
        {
            printf("\n\tWarning, unknown control network transport operating\n");
        }
    }
    free(IP);
    free(transport);
}

static void do_connect()
{
    struct _SstParams Params;
    SstStream reader;
    memset(&Params, 0, sizeof(Params));
    SSTSetNetworkCallback(ConnToolCallback);
    Params.RendezvousReaderCount = 1;
    if (screen)
    {
        Params.RegistrationMethod = SstRegisterScreen;
    }
    else
    {
        Params.RegistrationMethod = SstRegisterFile;
    }

    reader = SstReaderOpen("SstConnToolTemp", &Params, SMPI_COMM_WORLD);
    if (reader)
    {
        printf("Connection success, all is well!\n");
        SstReaderClose(reader);
        SstStreamDestroy(reader);
    }
    else
    {
        printf("This connection did not succeed.  Determine if IP addresses in "
               "use are appropriate, or if firewalls or other network-level "
               "artifacts might be causing a problem.\n\n");
    }
}

static void do_listen()
{
    struct _SstParams Params;
    SstStream writer;
    memset(&Params, 0, sizeof(Params));
    if (screen)
    {
        Params.RegistrationMethod = SstRegisterScreen;
    }
    else if (file)
    {
        Params.RegistrationMethod = SstRegisterFile;
    }
    SSTSetNetworkCallback(ConnToolCallback);
    Params.RendezvousReaderCount = 1;
    writer = SstWriterOpen("SstConnToolTemp", &Params, SMPI_COMM_WORLD);
    printf("Connection success, all is well!\n");
    SstWriterClose(writer);
    SstStreamDestroy(writer);
}
