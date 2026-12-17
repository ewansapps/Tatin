#pragma once
#include <stdint.h>
typedef struct _DNSServiceRef_t *DNSServiceRef; typedef uint32_t DNSServiceFlags; typedef int32_t DNSServiceErrorType;
#define kDNSServiceFlagsMoreComing 1
#define kDNSServiceFlagsAdd 2
#define kDNSServiceFlagsReturnIntermediates 0x1000
#define kDNSServiceFlagsSuppressUnusable 0x8000
#define kDNSServiceProtocol_IPv4 1
#define kDNSServiceProtocol_IPv6 2
#define kDNSServiceType_A 1
#define kDNSServiceType_AAAA 28
#define kDNSServiceErr_BadParam (-65540)
#define kDNSServiceErr_NoSuchRecord (-65554)
typedef void (*DNSServiceQueryRecordReply)(DNSServiceRef, DNSServiceFlags, uint32_t, DNSServiceErrorType, const char *, uint16_t, uint16_t, uint16_t, const void *, uint32_t, void *);
DNSServiceErrorType DNSServiceQueryRecord(DNSServiceRef *, DNSServiceFlags, uint32_t, const char *, uint16_t, uint16_t, DNSServiceQueryRecordReply, void *), DNSServiceProcessResult(DNSServiceRef);
void DNSServiceRefDeallocate(DNSServiceRef);
