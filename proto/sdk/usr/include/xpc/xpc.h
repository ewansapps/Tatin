#pragma once
#include <stdbool.h>
#include <dispatch/dispatch.h>
#include <mach/mach.h>
typedef void *xpc_object_t; typedef xpc_object_t xpc_connection_t; typedef const struct _xpc_type_s { int o; } *xpc_type_t; typedef void (^xpc_handler_t)(xpc_object_t);
extern const struct _xpc_type_s _xpc_type_dictionary, _xpc_type_connection, _xpc_type_error, _xpc_type_array;
#define XPC_TYPE_DICTIONARY (&_xpc_type_dictionary)
#define XPC_TYPE_CONNECTION (&_xpc_type_connection)
#define XPC_TYPE_ERROR (&_xpc_type_error)
#define XPC_TYPE_ARRAY (&_xpc_type_array)
#define XPC_CONNECTION_MACH_SERVICE_LISTENER 1
xpc_type_t xpc_get_type(xpc_object_t); xpc_object_t xpc_retain(xpc_object_t); void xpc_release(xpc_object_t);
xpc_object_t xpc_dictionary_create(const char *const *, const xpc_object_t *, size_t), xpc_dictionary_create_reply(xpc_object_t), xpc_dictionary_get_value(xpc_object_t, const char *);
void xpc_dictionary_set_value(xpc_object_t, const char *, xpc_object_t), xpc_dictionary_set_int64(xpc_object_t, const char *, int64_t), xpc_dictionary_set_uint64(xpc_object_t, const char *, uint64_t),
    xpc_dictionary_set_string(xpc_object_t, const char *, const char *), xpc_dictionary_set_bool(xpc_object_t, const char *, bool), xpc_dictionary_set_data(xpc_object_t, const char *, const void *, size_t);
bool xpc_dictionary_get_bool(xpc_object_t, const char *); int64_t xpc_dictionary_get_int64(xpc_object_t, const char *); uint64_t xpc_dictionary_get_uint64(xpc_object_t, const char *); const char *xpc_dictionary_get_string(xpc_object_t, const char *);
xpc_object_t xpc_array_create(const xpc_object_t *, size_t); void xpc_array_append_value(xpc_object_t, xpc_object_t);
xpc_connection_t xpc_connection_create_mach_service(const char *, dispatch_queue_t, uint64_t); void xpc_connection_set_event_handler(xpc_connection_t, xpc_handler_t);
void xpc_connection_resume(xpc_connection_t), xpc_connection_send_message(xpc_connection_t, xpc_object_t);
