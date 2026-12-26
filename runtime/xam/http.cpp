// XHTTP and XAuth on a console with no network: a title gets its sessions and requests, and every send fails. The first
// argument is the caller, 1 for a title.
#include <atomic>
#include <cstdint>

#include "core/log.h"
#include "xam/xam.h"

namespace xam {

using namespace kernel;

namespace {

constexpr uint32_t kKthreadLastError = 0x160;  // GetLastError's, in the thread's object
constexpr uint32_t kHttpInvalidUrl = 12005;
constexpr uint32_t kHttpNameNotResolved = 12007;
constexpr uint32_t kHttpIncorrectState = 12019;
constexpr uint32_t kNotLoggedOn = 0x80151802;

uint32_t NewHttpHandle() {
    static std::atomic<uint32_t> last = 0;
    return ++last;
}

// FALSE with the thread's last error
uint32_t FailHttp(uint32_t error) {
    W32(Current()->kthread + kKthreadLastError, error);
    return 0;
}

}  // namespace

XAM_EXPORT(0xC9, XHttpStartup) { return 1; }
XAM_EXPORT(0xCA, XHttpShutdown) { return 1; }
XAM_EXPORT(0xCB, XHttpOpen) { return NewHttpHandle(); }
XAM_EXPORT(0xCC, XHttpCloseHandle) { return 1; }

// (caller, session, server, port, flags)
XAM_EXPORT(0xCD, XHttpConnect) {
    LOGR("XHttpConnect %s: no network", a[2] ? ReadCString(a[2]).c_str() : "");
    return NewHttpHandle();
}

// (caller, handle, callback, notifications, reserved): the callback before it, none
XAM_EXPORT(0xCE, XHttpSetStatusCallback) { return 0; }
XAM_EXPORT(0xCF, XHttpOpenRequest) { return NewHttpHandle(); }
XAM_EXPORT(0xD1, XHttpSendRequest) { return FailHttp(kHttpNameNotResolved); }

// of a request never sent
XAM_EXPORT(0xD2, XHttpReceiveResponse) { return FailHttp(kHttpIncorrectState); }
XAM_EXPORT(0xD3, XHttpQueryHeaders) { return FailHttp(kHttpIncorrectState); }
XAM_EXPORT(0xD4, XHttpReadData) { return FailHttp(kHttpIncorrectState); }
XAM_EXPORT(0xD5, XHttpWriteData) { return FailHttp(kHttpIncorrectState); }

XAM_EXPORT(0xD7, XHttpSetOption) { return 1; }
XAM_EXPORT(0xD8, XHttpDoWork) { return 1; }
XAM_EXPORT(0xDC, XHttpCrackUrl) { return FailHttp(kHttpInvalidUrl); }

XAM_EXPORT(0x4BC, XamXAuthStartup) { return kNotLoggedOn; }

// (startups left out)
XAM_EXPORT(0x4BD, XamXAuthShutdown) {
    W32(a[0], 0);
    return 0;
}

// the memory the title gave the startup, for it to free: none kept
XAM_EXPORT(0x4EE, XamXAuthGetMemory) { return 0; }

}  // namespace xam
