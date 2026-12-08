/*
 * SPDX-FileCopyrightText: 2026 Oak Ridge National Laboratory and Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/******************************************************************************/
/*                                                                            */
/*                    X r d S s i S v S e r v i c e . c c                     */
/*                                                                            */
/* (c) 2017 by the Board of Trustees of the Leland Stanford, Jr., University  */
/*   Produced by Andrew Hanushevsky for Stanford University under contract    */
/*              DE-AC02-76-SFO0515 with the Department of Energy              */
/*                                                                            */
/* This file is part of the XRootD software suite.                            */
/*                                                                            */
/* XRootD is free software: you can redistribute it and/or modify it under    */
/* the terms of the GNU Lesser General Public License as published by the     */
/* Free Software Foundation, either version 3 of the License, or (at your     */
/* option) any later version.                                                 */
/*                                                                            */
/* XRootD is distributed in the hope that it will be useful, but WITHOUT      */
/* ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or      */
/* FITNESS FOR A PARTICULAR PURPOSE.  See the GNU Lesser General Public       */
/* License for more details.                                                  */
/*                                                                            */
/* You should have received a copy of the GNU Lesser General Public License   */
/* along with XRootD in a file called COPYING.LESSER (LGPL license) and file  */
/* COPYING (GPL license).  If not, see <http://www.gnu.org/licenses/>.        */
/*                                                                            */
/* The copyright holder's institutional names and contributor's names may not */
/* be used to endorse or promote products derived from this software without  */
/* specific prior written permission of the institution or contributor.       */
/******************************************************************************/

#include <algorithm> // std::reverse
#include <cerrno>
#include <climits> // INT_MAX
#include <complex>
#include <cstdlib> // strtod
#include <fcntl.h>
#include <iostream>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/types.h>

#include "XrdOuc/XrdOucTokenizer.hh"
#include "XrdSys/XrdSysPthread.hh"
#include "XrdSys/XrdSysTimer.hh"

#include "XrdSsi/XrdSsiErrInfo.hh"
#include "XrdSsi/XrdSsiRequest.hh"
#include "XrdSsi/XrdSsiResource.hh"

#include "AccessLog.h"
#include "XrdSsiSvService.hh"
#include "XrdSsiSvStreamActive.hh"
#include "XrdSsiSvStreamPassive.hh"

#include "adios2/common/ADIOSMacros.h"
#include "adios2/common/ADIOSTypes.h"
#include "adios2/core/GetContext.h"
#include "adios2/core/IO.h"
#include "adios2/helper/adiosFunctions.h"

using namespace std;

/******************************************************************************/
/*                               D e f i n e s                                */
/******************************************************************************/

#define TRACE(x) cerr << sName << ": " << x << endl

/******************************************************************************/
/*                      T h r e a d   I n t e r f a c e                       */
/******************************************************************************/

namespace
{
void *SvAdiosGet(void *svP)
{
    XrdSsiSvService *sessP = (XrdSsiSvService *)svP;
    sessP->doAdiosGet();
    return 0;
}

// Highest request wire-format version we accept: 0 = the original prefix and
// query-string forms (no version field), 1 = the `_adios` marker form. Policing
// it gives a future newer client a clear error, not a parse failure.
constexpr uint32_t kMaxWireVersion = 1;

// Record a rejected request in the access log (the normal entry is logged only
// after a successful read, which a rejection never reaches).
void LogReject(const std::string &file, const char *reason, uint32_t batch)
{
    if (!AccessLog::Instance().Enabled())
        return;
    AccessLog::Record rec;
    rec.file = file.c_str();
    rec.reject = reason;
    rec.batch = batch;
    AccessLog::Instance().Log(rec);
}

// Swap each scalar component's bytes in place, converting a buffer to the
// opposite endianness for delivery to a cross-endian client. Complex types
// swap their real and imaginary parts independently (each is one unit).
template <typename T>
struct SwapUnit
{
    using type = T;
};
template <typename T>
struct SwapUnit<std::complex<T>>
{
    using type = T;
};

template <typename T>
void SwapElements(char *buf, size_t byteCount)
{
    using U = typename SwapUnit<T>::type;
    for (size_t off = 0; off + sizeof(U) <= byteCount; off += sizeof(U))
        std::reverse(buf + off, buf + off + sizeof(U));
}

// Runtime-typed dispatch for the batch path (element type known only as DataType).
void SwapByType(char *buf, size_t byteCount, adios2::DataType t)
{
#define SWAP_CASE(T)                                                                               \
    else if (t == adios2::helper::GetDataType<T>())                                                \
    {                                                                                              \
        SwapElements<T>(buf, byteCount);                                                           \
    }
    if (false)
    {
    }
    ADIOS2_FOREACH_PRIMITIVE_STDTYPE_1ARG(SWAP_CASE)
#undef SWAP_CASE
}
}

/******************************************************************************/
/*                        S t a t i c   M e m b e r s                         */
/******************************************************************************/

char XrdSsiSvService::alertMsg[256];
int XrdSsiSvService::alertNum = 0;

/******************************************************************************/
/*                         L o c a l   C l a s s e s                          */
/******************************************************************************/

namespace
{
class AlertMsg : public XrdSsiRespInfoMsg
{
public:
    void RecycleMsg(bool sent = true)
    {
        free(msgBuf);
        delete this;
    }

    AlertMsg(char *aMsg) : XrdSsiRespInfoMsg(strdup(aMsg), strlen(aMsg)) {}
    ~AlertMsg() {}
};

// URL-decode a string (reverses percent-encoding)
// Handles %XX hex sequences and + for space
std::string UrlDecode(const std::string &str)
{
    std::string result;
    result.reserve(str.size());

    for (size_t i = 0; i < str.size(); ++i)
    {
        if (str[i] == '%' && i + 2 < str.size())
        {
            // Decode %XX hex sequence
            char hex[3] = {str[i + 1], str[i + 2], '\0'};
            char *endptr;
            long val = strtol(hex, &endptr, 16);
            if (endptr == hex + 2)
            {
                result += static_cast<char>(val);
                i += 2;
            }
            else
            {
                // Invalid hex sequence, keep as-is
                result += str[i];
            }
        }
        else if (str[i] == '+')
        {
            // + represents space in URL encoding
            result += ' ';
        }
        else
        {
            result += str[i];
        }
    }
    return result;
}
}

/******************************************************************************/
/*                              F i n i s h e d                               */
/******************************************************************************/

void XrdSsiSvService::Finished(XrdSsiRequest &rqstR, const XrdSsiRespInfo &rInfo, bool cancel)
{
    // We are called when the request has completed either because the response
    // was finally sent or the client cancelled the request. A request is
    // cancelled because the client requested it, unprovisioned the session, or
    // we lost the connection to the client. This provides us the opportunity to
    // reclaim any resources tied up with the request object.
    //
    //    const char *what = (cancel ? "cancelled" : "completed");

    //    TRACE("Request " << hex << &rqstR << dec << " has been " << what << " resp " <<
    //    rInfo.State());

    // Now free up resources depending on how we responded
    //
    switch (rInfo.rType)
    {
    case XrdSsiRespInfo::isData:
        // We use a fixed buffer. Otherwise, we would release it.
        break;
    case XrdSsiRespInfo::isError:
        // While error messages are copied, the object releases them.
        break;
    case XrdSsiRespInfo::isFile:
        // We responded with a file so we should close it
        TRACE("Closing fd=" << rInfo.fdnum);
        close(rInfo.fdnum);
        break;
    case XrdSsiRespInfo::isStream:
        // If we responded with a stream then delete it now
        TRACE("Deleting stream");
        delete rInfo.strmP;
        break;
    case XrdSsiRespInfo::isNone:
        // If a response has not been posted then we must have
        // cancelled before a response could have been posted.
        return;
        break;
    default:
        TRACE("Unknown response type, cannot complete!");
        break;
    }

    // The agent is actually called for finished since it bound to the request.
    // Hence we can delete this object to avoid a memory leak.
    //
    // UnBindRequest();
    delete this;
}

/******************************************************************************/
/*                               P r e p a r e                                */
/******************************************************************************/

bool XrdSsiSvService::Prepare(XrdSsiErrInfo &eInfo, const XrdSsiResource &rDesc)
{
    // Note that on the server, arguments resource.hAvoid and argument timeout are
    // meaningless and always set to zero. So, we ignore these. The static here
    // is to test some features that server-side provision has. The resource name
    // simply becomes our session name.
    //
    static int busyCount = 0;
    const char *rDest, *rName = rDesc.rName.c_str();

    // We test the "busy" return. A session of "/.../busy" triggers this and
    // eventualy we will fail the provision. We ignore MT issues for this.
    //
    if (strstr(rName, "/busy"))
    {
        busyCount++;
        if (busyCount & 0x3)
            eInfo.Set("Testing busy return...", EBUSY, 3);
        else
            eInfo.Set("Resource not available.", EINTR);
        return false;
    }

    // Here we test how the client recovers from an ENOENT. In the presence of a
    // redirector, the client should seek an alternate endpoint. This is triggered
    // if the name of the file has 'enoent'.
    //
    if (strstr(rName, "enoent"))
    {
        eInfo.Set("Resource not found.", ENOENT);
        return false;
    }

    // Here we test redirection. This is triggered by a resource name that contains
    // ">hostname:port"; the client is redirected to hostname:port
    //
    if ((rDest = index(rName, '>')))
    {
        const char *Colon = rindex(rDest + 1, ':');
        char hdest[256];
        int port = 0, hlen = 0;
        if (Colon)
        {
            port = atoi(Colon + 1);
            hlen = Colon - rDest - 1;
        }
        if (port <= 0 || !hlen || hlen >= (int)sizeof(hdest))
            eInfo.Set("Invalid redirect destination.", EINVAL);
        else
        {
            strncpy(hdest, rDest + 1, hlen);
            hdest[hlen] = 0;
            eInfo.Set(hdest, EAGAIN, port);
        }
        return false;
    }

    // We have cleared all the hurdles, so return true.
    //
    return true;
}

/******************************************************************************/
/*                        P r o c e s s R e q u e s t                         */
/******************************************************************************/

// This method gets called when a request comes in from a client for this
// particular session. There may be many active sessions at the same time.

void XrdSsiSvService::ProcessRequest(XrdSsiRequest &reqRef, XrdSsiResource &resRef)
{
    XrdSsiSvService *agent;

    // Since we want to support multiple requests in a single service, the simplest
    // way of doing this is to create a shadow service object that will own the
    // and actually process the request. So the service object created at startup
    // time simply dispatches these shadow services. The framework is unaware of
    // this and the shadow session is, in effect, our agent. There are more
    // efficient ways of doing this (e.g. a dedicated task object) but this is OK.
    // The agent will delete itself when the request is actually finished.
    //
    agent = new XrdSsiSvService(resRef.rName.c_str());
    agent->ProcessRequest4Me(&reqRef);
}
XrdSsiSvService::~XrdSsiSvService()
{
    if (sName)
        free(sName);
    if (m_responseBuffer != &m_respData[0])
        free(m_responseBuffer);
    if (m_FilePoolPtr == nullptr)
        std::cout << "Root XrdSsiSvService Destructor called" << std::endl;
}
/******************************************************************************/
/*         help function to split strings                                     */
/******************************************************************************/
std::vector<std::string> split(const std::string &s, char delim)
{
    std::vector<std::string> result;
    std::stringstream ss(s);
    std::string item;

    while (getline(ss, item, delim))
    {
        result.push_back(item);
    }

    return result;
}
/******************************************************************************/
/*                     P r o c e s s R e q u e s t 4 M e                      */
/******************************************************************************/

void XrdSsiSvService::ProcessRequest4Me(XrdSsiRequest *rqstP)
{
    XrdSsiResponder::Status respStat;
    XrdOucTokenizer reqInfo(0);
    XrdSsiStream *sP;
    char *quest, *reqData, *reqArgs = 0;
    int reqSize, fd;

    // We must take ownership of the request. This is crucial as the request needs
    // to know its session and the responder needs to know the request target.
    // Since the session and responder are one in the same we don't specify the
    // responder as the third argument.
    //
    BindRequest(*rqstP);

    // OK, we are ready to go, get the request and display it
    //
    reqData = rqstP->GetRequest(reqSize);
    TRACE(hex << rqstP << dec << ' ' << reqSize << " byte request: " << reqData);

    // Attach the request buffer to our tokenizer (here requests are all ASCII).
    //
    reqInfo.Attach(reqData);

    // Here we get the first token of the request (the command)
    //
    if ((reqData = reqInfo.GetLine()))
        reqData = reqInfo.GetToken(&reqArgs);
    else
    {
        RespondErr("Request not specified.", EINVAL);
        return;
    }

    // Process as needed. We do minimal error checking.
    //
    if (!strcmp(reqData, "alert"))
    {
        bool myMsg = false;
        reqData = reqInfo.GetToken(&reqArgs);
        if (!reqData || !(*reqData))
        {
            alertNum = 0;
            reqArgs = 0;
        }
        else
            alertNum = atoi(reqData);
        if (!reqArgs || !(*reqArgs))
            myMsg = true;
        else
            strncpy(alertMsg, reqArgs, sizeof(alertMsg));
        if (alertNum <= 0)
            alertNum = 1;
        for (int i = 0; i < alertNum; i++)
        {
            if (myMsg)
                snprintf(alertMsg, sizeof(alertMsg), "Alert msg %d", i + 1);
            AlertMsg *theMsg = new AlertMsg(alertMsg);
            Alert(*theMsg);
        }
        Respond("");
        return;
    }

    if (!strcmp(reqData, "delay"))
    {
        int dsec = atoi(reqArgs);
        if (dsec > 0)
            XrdSysTimer::Snooze(dsec);
        Respond("Delay completed.");
        return;
    }

    if (!strcmp(reqData, "echo"))
    {
        if ((quest = index(reqArgs, '?')))
        {
            *quest = 0;
            quest++;
        }
        Respond(reqArgs, quest);
        return;
    }

    if (!strcmp(reqData, "file"))
    {
        struct stat Stat;
        reqArgs = reqInfo.GetToken();
        if (!reqArgs || !(*reqArgs))
            RespondErr("File not specified.", EINVAL);
        else if ((fd = open(reqArgs, O_RDONLY)) < 0 || fstat(fd, &Stat))
            RespondErr(0, errno);
        else if ((respStat = SetResponse(Stat.st_size, fd)))
            ResponseFailed(respStat);
        return;
    }

    if (!strcmp(reqData, "relbuff"))
    {
        ReleaseRequestBuffer(); // Inherited from XrdSsiResponder!
        Respond("RelBuff() test completed.");
        return;
    }

    if (!strcmp(reqData, "stream")) // {active|passive} <sndsz> <file>
    {
        if (!reqArgs)
        {
            RespondErr("Stream args not specified.", EINVAL);
            return;
        }
        reqData = reqInfo.GetToken();
        if (reqData && !strcmp(reqArgs, "active"))
            streamActv = true;
        else if (reqData && !strcmp(reqArgs, "passive"))
            streamActv = false;
        else
        {
            RespondErr("Stream type is invalid.", EINVAL);
            return;
        }
        reqData = reqInfo.GetToken();
        streamRdSz = (reqData ? atoi(reqData) : 0);
        if (streamRdSz <= 0)
        {
            RespondErr("Stream sndsz is invalid.", EINVAL);
            return;
        }
        reqData = reqInfo.GetToken();
        if (!reqData || *reqData != '/')
        {
            RespondErr("Stream file is invalid.", EINVAL);
            return;
        }
        if ((fd = open(reqData, O_RDONLY)) < 0)
        {
            RespondErr("Unable to open file", errno);
            return;
        }
        if (streamActv)
            sP = new XrdSsiSvStreamActive(fd, streamRdSz);
        else
            sP = new XrdSsiSvStreamPassive(fd, streamRdSz);
        if ((respStat = SetResponse(sP)))
            ResponseFailed(respStat);
        return;
    }

#define HasPrefix(s, p) (s.compare(0, sizeof(p) - 1, p) == 0)
    if (!strcmp(reqData, "batchget"))
    {
        // Parse parameters. Two formats are supported:
        // Legacy (pipe-delimited): header|var1|var2  (each section is &-separated)
        // New (flat &-delimited):  header&Varname=x&params&Varname=y&params
        // Detect by presence of '|' in the args.
        std::string allArgs(reqArgs ? reqArgs : "");

        // If legacy pipe format, replace pipes with &Varname marker boundaries
        // by expanding "|Varname=" to "&Varname=" and "|" alone to "&"
        if (allArgs.find('|') != std::string::npos)
        {
            std::string expanded;
            expanded.reserve(allArgs.size());
            for (size_t i = 0; i < allArgs.size(); i++)
            {
                if (allArgs[i] == '|')
                {
                    expanded += '&';
                }
                else
                {
                    expanded += allArgs[i];
                }
            }
            allArgs = std::move(expanded);
        }

        std::vector<std::string> allParams = split(allArgs, '&');

        std::string Filename;
        std::string EngineParams;
        bool ArrayOrder = true;
        uint32_t RequestUUID = 0;     // file id from client metadata; 0 = no check
        uint32_t WireVersion = 0;     // request format version; absent/0 = original
        bool ClientBigEndian = false; // client native byte order; absent = little
        bool SizeOnly = false;        // HEAD: respond with the byte count, read nothing
        size_t NVars = 0;

        struct VarRequest
        {
            std::string VarName;
            size_t StepStart = 0;
            size_t StepCount = 1;
            size_t BlockID = (size_t)-1;
            adios2::Dims Start, Count;
            double AccuracyError = 0.0;
            double AccuracyNorm = 0.0;
            bool AccuracyRelative = false;
            size_t dataSize = 0;
        };
        std::vector<VarRequest> varRequests;
        VarRequest *cur = nullptr; // points into varRequests

        for (auto &param : allParams)
        {
            if (HasPrefix(param, "Varname="))
            {
                // Start a new variable section
                varRequests.emplace_back();
                cur = &varRequests.back();
                std::size_t pos = param.find("=") + 1;
                cur->VarName = UrlDecode(param.substr(pos));
            }
            else if (cur)
            {
                // Per-variable parameter
                if (HasPrefix(param, "StepStart="))
                {
                    std::size_t pos = param.find("=") + 1;
                    std::stringstream sstream(param.substr(pos));
                    sstream >> cur->StepStart;
                }
                else if (HasPrefix(param, "StepCount="))
                {
                    std::size_t pos = param.find("=") + 1;
                    std::stringstream sstream(param.substr(pos));
                    sstream >> cur->StepCount;
                }
                else if (HasPrefix(param, "Block="))
                {
                    std::size_t pos = param.find("=") + 1;
                    std::stringstream sstream(param.substr(pos));
                    sstream >> cur->BlockID;
                }
                else if (HasPrefix(param, "Count="))
                {
                    std::size_t pos = param.find("=") + 1;
                    std::stringstream sstream(param.substr(pos));
                    size_t C;
                    char comma;
                    while (sstream >> C)
                    {
                        cur->Count.push_back(C);
                        sstream >> comma;
                    }
                }
                else if (HasPrefix(param, "Start="))
                {
                    std::size_t pos = param.find("=") + 1;
                    std::stringstream sstream(param.substr(pos));
                    size_t S;
                    char comma;
                    while (sstream >> S)
                    {
                        cur->Start.push_back(S);
                        sstream >> comma;
                    }
                }
                else if (HasPrefix(param, "AccuracyError="))
                {
                    std::size_t pos = param.find("=") + 1;
                    std::stringstream sstream(param.substr(pos));
                    sstream >> cur->AccuracyError;
                }
                else if (HasPrefix(param, "AccuracyNorm="))
                {
                    // strtod, not operator>>: Linf_norm is infinity, sent as "inf".
                    cur->AccuracyNorm = std::strtod(param.c_str() + param.find("=") + 1, nullptr);
                }
                else if (HasPrefix(param, "AccuracyRelative="))
                {
                    std::size_t pos = param.find("=") + 1;
                    std::stringstream sstream(param.substr(pos));
                    int rel;
                    sstream >> rel;
                    cur->AccuracyRelative = (rel != 0);
                }
            }
            else
            {
                // Shared parameter (before first Varname=)
                if (HasPrefix(param, "Filename="))
                {
                    std::size_t pos = param.find("=") + 1;
                    Filename = UrlDecode(param.substr(pos));
                }
                else if (HasPrefix(param, "RMOrder="))
                {
                    std::size_t pos = param.find("=") + 1;
                    std::stringstream sstream(param.substr(pos));
                    size_t A;
                    sstream >> A;
                    ArrayOrder = (bool)A;
                }
                else if (HasPrefix(param, "NVars="))
                {
                    std::size_t pos = param.find("=") + 1;
                    std::stringstream sstream(param.substr(pos));
                    sstream >> NVars;
                }
                else if (HasPrefix(param, "EngineParams="))
                {
                    std::size_t pos = param.find("=") + 1;
                    EngineParams = UrlDecode(param.substr(pos));
                }
                else if (HasPrefix(param, "FileUUID="))
                {
                    std::size_t pos = param.find("=") + 1;
                    std::stringstream sstream(param.substr(pos));
                    sstream >> RequestUUID;
                }
                else if (HasPrefix(param, "WireVersion="))
                {
                    std::size_t pos = param.find("=") + 1;
                    std::stringstream sstream(param.substr(pos));
                    sstream >> WireVersion;
                }
                else if (HasPrefix(param, "ClientBigEndian="))
                {
                    std::size_t pos = param.find("=") + 1;
                    std::stringstream sstream(param.substr(pos));
                    int be = 0;
                    sstream >> be;
                    ClientBigEndian = (be != 0);
                }
                else if (HasPrefix(param, "SizeOnly="))
                {
                    std::size_t pos = param.find("=") + 1;
                    std::stringstream sstream(param.substr(pos));
                    int so = 0;
                    sstream >> so;
                    SizeOnly = (so != 0);
                }
            }
        }

        NVars = varRequests.size(); // trust actual count over NVars param

        if (Filename.empty() || NVars == 0)
        {
            LogReject(Filename, "badparams", static_cast<uint32_t>(NVars));
            RespondErr("batchget: invalid parameters", EINVAL);
            return;
        }
        if (WireVersion > kMaxWireVersion)
        {
            LogReject(Filename, "version", static_cast<uint32_t>(NVars));
            std::string msg = "batchget: unsupported request protocol version " +
                              std::to_string(WireVersion) + "; this server supports up to " +
                              std::to_string(kMaxWireVersion);
            RespondErr(msg.c_str(), EINVAL);
            return;
        }
        // Deliver data in the client's byte order; swap at the packing boundary below.
        const bool swapByteOrder = (ClientBigEndian != !adios2::helper::IsLittleEndian());

        try
        {
            auto poolEntry = m_FilePoolPtr->GetFree(Filename, ArrayOrder, EngineParams);
            auto engine = poolEntry.file->m_engine;
            auto io = poolEntry.file->m_io;

            // Reject if the client's file id doesn't match the file we opened
            // (stale cached metadata); 0 = client has no id, no check.
            if (RequestUUID != 0 && engine.FileUUID() != RequestUUID)
            {
                LogReject(Filename, "identity", static_cast<uint32_t>(NVars));
                RespondErr("batchget: file identity mismatch; remote metadata is stale", EINVAL);
                return;
            }

            // Compute sizes for each variable and total response size
            // Response format: [uint64_t NVars][uint64_t size_0]...[size_N-1][data_0]...[data_N-1]
            size_t headerSize = sizeof(uint64_t) + NVars * sizeof(uint64_t);
            size_t totalDataSize = 0;
            std::vector<size_t> dataSizes(NVars);

            for (size_t v = 0; v < NVars; v++)
            {
                auto &vr = varRequests[v];
                adios2::DataType TypeOfVar = io.InquireVariableType(vr.VarName);
                if (TypeOfVar == adios2::DataType::None)
                {
                    LogReject(Filename, "novar", static_cast<uint32_t>(NVars));
                    RespondErr("batchget: unknown variable", EINVAL);
                    return;
                }

                // Inline Selection — no Variable mutation; safe under shared engine.
                auto sel = vr.Start.size() ? adios2::Selection::BoundingBox(vr.Start, vr.Count)
                                           : adios2::Selection::All();
                sel.SetSteps(vr.StepStart, vr.StepCount);
                if (vr.BlockID != (size_t)-1)
                    sel.SetBlock(vr.BlockID);

#define BATCHGET_SIZE(T)                                                                           \
    else if (TypeOfVar == adios2::helper::GetDataType<T>())                                        \
    {                                                                                              \
        adios2::Variable<T> var = io.InquireVariable<T>(vr.VarName);                               \
        dataSizes[v] = var.SelectionSize(sel) * sizeof(T);                                         \
    }
                if (false)
                {
                }
                ADIOS2_FOREACH_PRIMITIVE_STDTYPE_1ARG(BATCHGET_SIZE)
#undef BATCHGET_SIZE
                totalDataSize += dataSizes[v];
            }

            if (SizeOnly)
            {
                // HEAD support: report the framed byte count a batchget would
                // return, as ASCII; nothing is read.
                int n = snprintf(m_respData, sizeof(m_respData), "%llu",
                                 (unsigned long long)(headerSize + totalDataSize));
                m_responseBuffer = m_respData;
                m_responseBufferSize = (size_t)n;
                pthread_t tid;
                XrdSysThread::Run(&tid, SvAdiosGet, (void *)this, 0, "batchget");
                return; // poolEntry auto-returns to pool
            }

            // Allocate response buffer
            m_responseBufferSize = headerSize + totalDataSize;
            m_responseBuffer = (char *)malloc(m_responseBufferSize);
            if (!m_responseBuffer)
            {
                LogReject(Filename, "alloc", static_cast<uint32_t>(NVars));
                RespondErr("batchget: allocation failed", ENOMEM);
                return;
            }

            // Write header
            char *writePtr = m_responseBuffer;
            uint64_t nv = NVars;
            memcpy(writePtr, &nv, sizeof(uint64_t));
            writePtr += sizeof(uint64_t);
            for (size_t v = 0; v < NVars; v++)
            {
                uint64_t sz = dataSizes[v];
                memcpy(writePtr, &sz, sizeof(uint64_t));
                writePtr += sizeof(uint64_t);
            }

            // ctx != null: queue-and-perform (shareable engine).
            // ctx == null: legacy SetSelection+Sync (exclusive engine).
            auto ctx = engine.NewGetContext();
            for (size_t v = 0; v < NVars; v++)
            {
                auto &vr = varRequests[v];
                adios2::DataType TypeOfVar = io.InquireVariableType(vr.VarName);

                auto sel = vr.Start.size() ? adios2::Selection::BoundingBox(vr.Start, vr.Count)
                                           : adios2::Selection::All();
                sel.SetSteps(vr.StepStart, vr.StepCount);
                if (vr.BlockID != (size_t)-1)
                    sel.SetBlock(vr.BlockID);
                if (vr.AccuracyError != 0.0 || vr.AccuracyNorm != 0.0)
                    sel.SetAccuracy(vr.AccuracyError, vr.AccuracyNorm, vr.AccuracyRelative);

#define BATCHGET_READ(T)                                                                           \
    else if (TypeOfVar == adios2::helper::GetDataType<T>())                                        \
    {                                                                                              \
        adios2::Variable<T> var = io.InquireVariable<T>(vr.VarName);                               \
        if (ctx)                                                                                   \
        {                                                                                          \
            engine.Get(*ctx, var, (T *)writePtr, sel);                                             \
        }                                                                                          \
        else                                                                                       \
        {                                                                                          \
            if (vr.BlockID != (size_t)-1)                                                          \
                var.SetBlockSelection(vr.BlockID);                                                 \
            var.SetStepSelection({vr.StepStart, vr.StepCount});                                    \
            if (vr.Start.size())                                                                   \
                var.SetSelection({vr.Start, vr.Count});                                            \
            if (vr.AccuracyError != 0.0 || vr.AccuracyNorm != 0.0)                                 \
                var.SetAccuracy({vr.AccuracyError, vr.AccuracyNorm, vr.AccuracyRelative});         \
            engine.Get(var, (T *)writePtr, adios2::Mode::Sync);                                    \
        }                                                                                          \
    }
                if (false)
                {
                }
                ADIOS2_FOREACH_PRIMITIVE_STDTYPE_1ARG(BATCHGET_READ)
#undef BATCHGET_READ
                writePtr += dataSizes[v];
            }
            if (ctx)
            {
                engine.PerformGets(*ctx);
            }

            // Convert the response to the client's byte order (framing + each
            // variable's data) when it differs from ours.
            if (swapByteOrder)
            {
                char *dp = m_responseBuffer + headerSize;
                for (size_t v = 0; v < NVars; v++)
                {
                    SwapByType(dp, dataSizes[v], io.InquireVariableType(varRequests[v].VarName));
                    dp += dataSizes[v];
                }
                SwapElements<uint64_t>(m_responseBuffer, headerSize);
            }

            // Track bytes served and operation count
            poolEntry.file->m_BytesSent += totalDataSize;
            poolEntry.file->m_OperationCount += NVars;

            if (AccessLog::Instance().Enabled())
            {
                for (size_t v = 0; v < NVars; v++)
                {
                    auto &vr = varRequests[v];
                    AccessLog::Record rec;
                    rec.file = Filename.c_str();
                    rec.var = &vr.VarName;
                    rec.step = vr.StepStart;
                    rec.stepCount = vr.StepCount;
                    rec.start = &vr.Start;
                    rec.count = &vr.Count;
                    rec.blockID = vr.BlockID;
                    rec.accuracyError = vr.AccuracyError;
                    rec.bytes = dataSizes[v];
                    rec.batch = static_cast<uint32_t>(NVars);
                    AccessLog::Instance().Log(rec);
                }
            }

            // Send response via detached thread (same pattern as single get)
            // poolEntry auto-returns to pool when it goes out of scope
            pthread_t tid;
            XrdSysThread::Run(&tid, SvAdiosGet, (void *)this, 0, "batchget");
        }
        catch (const std::exception &exc)
        {
            LogReject(Filename, "exception", static_cast<uint32_t>(NVars));
            std::string msg = std::string("batchget: exception during processing: ") + exc.what();
            RespondErr(msg.c_str(), EINVAL);
        }
        return;
    }
    if (!strcmp(reqData, "get"))
    {
        std::string Filename;
        std::string VarName;
        std::string EngineParams;
        adios2::Dims Start, Count;
        size_t BlockID = (size_t)-1, DimCount = 0, StepStart = 0;
        size_t StepCount = 1;
        bool ArrayOrder = true;
        uint32_t RequestUUID = 0;     // file id from client metadata; 0 = no check
        uint32_t WireVersion = 0;     // request format version; absent/0 = original
        bool ClientBigEndian = false; // client native byte order; absent = little
        bool SizeOnly = false;        // HEAD: respond with the byte count, read nothing
        // Accuracy parameters
        double AccuracyError = 0.0;
        double AccuracyNorm = 0.0;
        bool AccuracyRelative = false;
        std::vector<std::string> requestParams = split(reqArgs, '&');
        for (auto &param : requestParams)
        {
            if (HasPrefix(param, "Filename="))
            {
                std::size_t pos = param.find("=") + 1;
                Filename = UrlDecode(param.substr(pos));
            }
            else if (HasPrefix(param, "Varname="))
            {
                std::size_t pos = param.find("=") + 1;
                VarName = UrlDecode(param.substr(pos));
            }
            else if (HasPrefix(param, "RMOrder="))
            {
                std::size_t pos = param.find("=") + 1;
                std::stringstream sstream(param.substr(pos));
                size_t A;
                sstream >> A;
                ArrayOrder = (bool)A;
            }
            else if (HasPrefix(param, "Dims="))
            {
                std::size_t pos = param.find("=") + 1;
                std::stringstream sstream(param.substr(pos));
                sstream >> DimCount;
            }
            else if (HasPrefix(param, "StepCount="))
            {
                std::size_t pos = param.find("=") + 1;
                std::stringstream sstream(param.substr(pos));
                sstream >> StepCount;
            }
            else if (HasPrefix(param, "StepStart="))
            {
                std::size_t pos = param.find("=") + 1;
                std::stringstream sstream(param.substr(pos));
                sstream >> StepStart;
            }
            else if (HasPrefix(param, "Block="))
            {
                std::size_t pos = param.find("=") + 1;
                std::stringstream sstream(param.substr(pos));
                sstream >> BlockID;
            }
            else if (HasPrefix(param, "Count="))
            {
                std::size_t pos = param.find("=") + 1;
                std::stringstream sstream(param.substr(pos));
                size_t C;
                char comma;
                while (sstream >> C)
                {
                    Count.push_back(C);
                    sstream >> comma;
                }
            }
            else if (HasPrefix(param, "Start="))
            {
                std::size_t pos = param.find("=") + 1;
                std::stringstream sstream(param.substr(pos));
                size_t S;
                char comma;
                while (sstream >> S)
                {
                    Start.push_back(S);
                    sstream >> comma;
                }
            }
            else if (HasPrefix(param, "AccuracyError="))
            {
                std::size_t pos = param.find("=") + 1;
                std::stringstream sstream(param.substr(pos));
                sstream >> AccuracyError;
            }
            else if (HasPrefix(param, "AccuracyNorm="))
            {
                // strtod, not operator>>: Linf_norm is infinity, sent as "inf".
                AccuracyNorm = std::strtod(param.c_str() + param.find("=") + 1, nullptr);
            }
            else if (HasPrefix(param, "AccuracyRelative="))
            {
                std::size_t pos = param.find("=") + 1;
                std::stringstream sstream(param.substr(pos));
                int rel;
                sstream >> rel;
                AccuracyRelative = (rel != 0);
            }
            else if (HasPrefix(param, "EngineParams="))
            {
                std::size_t pos = param.find("=") + 1;
                EngineParams = UrlDecode(param.substr(pos));
            }
            else if (HasPrefix(param, "FileUUID="))
            {
                std::size_t pos = param.find("=") + 1;
                std::stringstream sstream(param.substr(pos));
                sstream >> RequestUUID;
            }
            else if (HasPrefix(param, "WireVersion="))
            {
                std::size_t pos = param.find("=") + 1;
                std::stringstream sstream(param.substr(pos));
                sstream >> WireVersion;
            }
            else if (HasPrefix(param, "ClientBigEndian="))
            {
                std::size_t pos = param.find("=") + 1;
                std::stringstream sstream(param.substr(pos));
                int be = 0;
                sstream >> be;
                ClientBigEndian = (be != 0);
            }
            else if (HasPrefix(param, "SizeOnly="))
            {
                std::size_t pos = param.find("=") + 1;
                std::stringstream sstream(param.substr(pos));
                int so = 0;
                sstream >> so;
                SizeOnly = (so != 0);
            }
        }
        if (WireVersion > kMaxWireVersion)
        {
            LogReject(Filename, "version", 1);
            std::string msg = "get: unsupported request protocol version " +
                              std::to_string(WireVersion) + "; this server supports up to " +
                              std::to_string(kMaxWireVersion);
            RespondErr(msg.c_str(), EINVAL);
            return;
        }
        // Deliver data in the client's byte order; swap at the packing boundary below.
        const bool swapByteOrder = (ClientBigEndian != !adios2::helper::IsLittleEndian());
        //  Get a "anonymous" engine with this file open with this array order.
        //  (any other differentiating characteristics of an ADIOS Open should be included in these
        //  parameters.) We'll use this engine for the Get(), then return it to the pool. Memory to
        //  hold data from this Get is allocated here, but associated with this instance and is only
        //  destroyed when this instance is destroyed. We use a small buffer in the instance for
        //  small gets to avoid malloc overhead. There is only one filePool object that is ever
        //  used, that of the original XrdSsiSvService object for ADIOS.  Each "child" of this
        //  object has a pointer to the parent's object.
        try
        {
            {
                // Scope the poolEntry so it auto-returns to pool on exit
                auto poolEntry = m_FilePoolPtr->GetFree(Filename, ArrayOrder, EngineParams);
                auto engine = poolEntry.file->m_engine;
                auto io = poolEntry.file->m_io;

                // Metadata-identity check (0 = client has no id, enforces nothing).
                if (RequestUUID != 0 && engine.FileUUID() != RequestUUID)
                {
                    LogReject(Filename, "identity", 1);
                    RespondErr("get: file identity mismatch; remote metadata is stale", EINVAL);
                    return;
                }
                adios2::Box<adios2::Dims> varSel(Start, Count);
                adios2::DataType TypeOfVar = io.InquireVariableType(VarName);
                if (TypeOfVar == adios2::DataType::None)
                {
                    LogReject(Filename, "novar", 1);
                    RespondErr("get: unknown variable", EINVAL);
                    return;
                }
                auto sel = Start.size() ? adios2::Selection::BoundingBox(Start, Count)
                                        : adios2::Selection::All();
                sel.SetSteps(StepStart, StepCount);
                if (BlockID != (size_t)-1)
                    sel.SetBlock(BlockID);
                if (AccuracyError != 0.0 || AccuracyNorm != 0.0)
                    sel.SetAccuracy(AccuracyError, AccuracyNorm, AccuracyRelative);

                // ctx != null: ctx-form; ctx == null: legacy SetSelection+Sync.
                auto ctx = engine.NewGetContext();

#define GET(T)                                                                                     \
    else if (TypeOfVar == adios2::helper::GetDataType<T>())                                        \
    {                                                                                              \
        adios2::Variable<T> var = io.InquireVariable<T>(VarName);                                  \
        m_responseBufferSize = var.SelectionSize(sel) * sizeof(T);                                 \
        if (!SizeOnly)                                                                             \
        {                                                                                          \
            if (m_responseBufferSize > sizeof(m_respData))                                         \
                m_responseBuffer = (char *)malloc(m_responseBufferSize);                           \
            else                                                                                   \
                m_responseBuffer = &m_respData[0];                                                 \
            if (ctx)                                                                               \
            {                                                                                      \
                engine.Get(*ctx, var, (T *)m_responseBuffer, sel);                                 \
                engine.PerformGets(*ctx);                                                          \
            }                                                                                      \
            else                                                                                   \
            {                                                                                      \
                if (BlockID != (size_t)-1)                                                         \
                    var.SetBlockSelection(BlockID);                                                \
                var.SetStepSelection({StepStart, StepCount});                                      \
                if (Start.size())                                                                  \
                    var.SetSelection(varSel);                                                      \
                if (AccuracyError != 0.0 || AccuracyNorm != 0.0)                                   \
                    var.SetAccuracy({AccuracyError, AccuracyNorm, AccuracyRelative});              \
                engine.Get(var, (T *)m_responseBuffer, adios2::Mode::Sync);                        \
            }                                                                                      \
            if (swapByteOrder)                                                                     \
                SwapElements<T>(m_responseBuffer, m_responseBufferSize);                           \
        }                                                                                          \
    }
                if (false)
                {
                }
                ADIOS2_FOREACH_PRIMITIVE_STDTYPE_1ARG(GET)
#undef GET
                if (SizeOnly)
                {
                    // HEAD support: report the byte count a get would return,
                    // as ASCII; nothing was read, so no accounting either.
                    int n = snprintf(m_respData, sizeof(m_respData), "%llu",
                                     (unsigned long long)m_responseBufferSize);
                    m_responseBuffer = m_respData;
                    m_responseBufferSize = (size_t)n;
                    pthread_t tid;
                    XrdSysThread::Run(&tid, SvAdiosGet, (void *)this, 0, "get");
                    return; // poolEntry auto-returns to pool
                }
                // Track bytes served and operation count
                poolEntry.file->m_BytesSent += m_responseBufferSize;
                poolEntry.file->m_OperationCount++;

                if (AccessLog::Instance().Enabled())
                {
                    AccessLog::Record rec;
                    rec.file = Filename.c_str();
                    rec.var = &VarName;
                    rec.step = StepStart;
                    rec.stepCount = StepCount;
                    rec.start = &Start;
                    rec.count = &Count;
                    rec.blockID = BlockID;
                    rec.accuracyError = AccuracyError;
                    rec.bytes = m_responseBufferSize;
                    rec.batch = 1;
                    AccessLog::Instance().Log(rec);
                }
            } // poolEntry returned to pool here
            pthread_t tid;
            XrdSysThread::Run(&tid, SvAdiosGet, (void *)this, 0, "get");
        }
        catch (const std::exception &exc)
        {
            LogReject(Filename, "exception", 1);
            std::string errMsg = std::string("Exception in Get: ") + exc.what();
            RespondErr(errMsg.c_str(), EINVAL);
        }
        // detached thread. Memory should not be deallocated yet,
        // only if a thread is finished
        return;
    }
    // Ok we don't know what this is
    //
    RespondErr("Invalid request.", EINVAL);
}

/******************************************************************************/
/*                        H e l p e r   M e t h o d s                         */
/******************************************************************************/
/******************************************************************************/
/*                             C o p y 2 B u f f                              */
/******************************************************************************/

int XrdSsiSvService::Copy2Buff(char *dest, int dsz, const char *src, int ssz)
{
    if (ssz <= dsz)
    {
        memcpy(dest, src, ssz);
        return ssz;
    }

    memcpy(dest, src, dsz - 1);
    dest[dsz - 1] = 0;
    return dsz;
}

/******************************************************************************/
/*                               R e s p o n d                                */
/******************************************************************************/

void XrdSsiSvService::Respond(const char *rData, const char *mData) { AdiosRespond(rData, mData); }

void XrdSsiSvService::AdiosRespond(const char *rData, const char *mData)
{
    XrdSsiResponder::Status rc;
    int rLen;

    // Handle meta data first. We copy the metadata into a buffer that must live
    // even after we return because the data may be sent later.
    //
    if (mData && *mData)
    {
        rLen = strlen(mData) + 1;
        if (mData != m_respMeta)
            rLen = Copy2Buff(m_respMeta, sizeof(m_respMeta), mData, rLen);
        if ((rc = SetMetadata(m_respMeta, rLen)))
            ResponseFailed(rc);
    }

    // Check if all we are doing is sending metadata
    //
    //    if (!(*rData))
    //    {if ((rc = SetNilResponse())) ResponseFailed(rc);
    //        return;
    //    }

    // We copy the response into a buffer that must live even after we return to
    // the caller because the data in that buffer will be sent back to the client.
    //
    // XrdSsiResponder::SetResponse takes an int length, so a single response is
    // capped at ~2 GiB.  Reject an over-large response with a clear error rather
    // than silently truncating it into a corrupt reply.  (Lifting this needs the
    // streaming/chunked response path, not yet supported.)
    if (m_responseBufferSize > static_cast<size_t>(INT_MAX))
    {
        RespondErr("response exceeds the 2 GiB single-response limit; request a "
                   "smaller selection or fewer variables per batch",
                   EFBIG);
        return;
    }
    rLen = static_cast<int>(m_responseBufferSize);
    // We use the inherited method XrdSsiResponder::SetResponse to post the response
    // Note we always send the null byte to make it easy on the client :-)
    //
    if ((rc = SetResponse(m_responseBuffer, rLen)))
        ResponseFailed(rc);
}

/******************************************************************************/
/*                            R e s p o n d E r r                             */
/******************************************************************************/

void XrdSsiSvService::RespondErr(const char *eText, int eNum)
{
    XrdSsiResponder::Status respStat;

    if (!eText)
        eText = strerror(eNum);
    respStat = SetErrResponse(eText, eNum);
    if (respStat != XrdSsiResponder::wasPosted)
        ResponseFailed(respStat);
}

/******************************************************************************/
/*                        R e s p o n s e F a i l e d                         */
/******************************************************************************/

void XrdSsiSvService::ResponseFailed(XrdSsiResponder::Status rc)
{

    // Determine why we could not set a response. This should never happen for our
    // simple example as everything is serialized.
    //
    switch (rc)
    {
    case notPosted:
        TRACE("Response failed; duplicate response");
        break;
    case notActive:
        TRACE("Response failed; request inactive");
        delete this;
        break;
    default:
        TRACE("Response failed; unknown error");
        break;
    }
}

/******************************************************************************/
/* Private:                    S e n d A l e r t                              */
/******************************************************************************/

void XrdSsiSvService::SendAlert(char *aMsg, int aNum)
{
    XrdSsiRespInfoMsg *theMsg;
    char mBuff[256];

    // Send alert
    //
    for (int i = 0; i < aNum; i++)
    {
        snprintf(mBuff, sizeof(mBuff), "%d: %s", i + 1, aMsg);
        theMsg = new AlertMsg(mBuff);
        Alert(*theMsg);
    }
}
