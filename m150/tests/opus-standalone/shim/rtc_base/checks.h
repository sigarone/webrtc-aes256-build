// Host-test stand-in for the WebRTC check macros used by opus_interface.cc.
#ifndef SHIM_RTC_BASE_CHECKS_H_
#define SHIM_RTC_BASE_CHECKS_H_
#include <cstdio>
#include <cstdlib>
#define RTC_DCHECK(c) ((void)0)
#define RTC_DCHECK_EQ(a, b) ((void)0)
#define RTC_DCHECK_GT(a, b) ((void)0)
#define RTC_DCHECK_GE(a, b) ((void)0)
#define RTC_CHECK(c) do { if (!(c)) { std::fprintf(stderr, "CHECK failed\n"); std::abort(); } } while (0)
#endif
