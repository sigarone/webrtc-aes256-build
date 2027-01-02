// Host-test stand-in for RTC_LOG: swallows the stream.
#ifndef SHIM_RTC_BASE_LOGGING_H_
#define SHIM_RTC_BASE_LOGGING_H_
namespace shim_log {
struct Null { template <class T> Null& operator<<(const T&) { return *this; } };
}
enum { LS_VERBOSE, LS_INFO, LS_WARNING, LS_ERROR };
#define RTC_LOG(sev) ::shim_log::Null()
#endif
