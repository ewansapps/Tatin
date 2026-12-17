#pragma once
#include <sys/types.h>
typedef unsigned mach_port_t, mach_port_name_t, mach_port_right_t, mach_port_seqno_t, mach_msg_bits_t, mach_msg_size_t, mach_msg_timeout_t,
    mach_msg_type_name_t, mach_msg_type_number_t, mach_msg_copy_options_t, mach_msg_descriptor_type_t, mach_msg_trailer_type_t, mach_msg_trailer_size_t;
typedef int kern_return_t, mach_msg_id_t, mach_msg_option_t, mach_msg_return_t, mach_port_delta_t; typedef mach_port_t task_t;
#define KERN_SUCCESS 0
#define MACH_MSG_SUCCESS 0
#define MACH_PORT_NULL 0
#define MACH_PORT_RIGHT_SEND 0
#define MACH_PORT_RIGHT_RECEIVE 1
#define MACH_PORT_RIGHT_SEND_ONCE 2
#define MACH_PORT_RIGHT_PORT_SET 3
#define MACH_PORT_RIGHT_DEAD_NAME 4
#define MACH_MSG_TYPE_MOVE_RECEIVE 16
#define MACH_MSG_TYPE_MOVE_SEND 17
#define MACH_MSG_TYPE_MOVE_SEND_ONCE 18
#define MACH_MSG_TYPE_COPY_SEND 19
#define MACH_MSG_TYPE_MAKE_SEND 20
#define MACH_MSG_TYPE_MAKE_SEND_ONCE 21
#define MACH_MSG_TYPE_PORT_SEND 17
#define MACH_MSG_TYPE_PORT_SEND_ONCE 18
#define MACH_MSGH_BITS_COMPLEX 0x80000000U
#define MACH_MSGH_BITS(r, l) ((r) | ((l) << 8))
#define MACH_MSGH_BITS_REMOTE(b) ((b) & 0x1f)
#define MACH_MSGH_BITS_LOCAL(b) (((b) & 0x1f00) >> 8)
#define MACH_SEND_MSG 1
#define MACH_RCV_MSG 2
#define MACH_RCV_LARGE 4
#define MACH_SEND_TIMEOUT 0x10
#define MACH_RCV_TIMEOUT 0x100
#define MACH_MSG_TIMEOUT_NONE 0
#define MACH_RCV_TIMED_OUT 0x10004003
#define MACH_MSG_TRAILER_FORMAT_0 0
#define MACH_RCV_TRAILER_NULL 0
#define MACH_RCV_TRAILER_AUDIT 3
#define MACH_RCV_TRAILER_TYPE(x) (((x) & 0xf) << 28)
#define MACH_RCV_TRAILER_ELEMENTS(x) (((x) & 0xf) << 24)
#define MACH_MSG_PORT_DESCRIPTOR 0
#define MACH_MSG_OOL_DESCRIPTOR 1
#define MACH_MSG_PHYSICAL_COPY 0
#define MACH_MSG_VIRTUAL_COPY 1
#define TASK_BOOTSTRAP_PORT 4
#pragma pack(push, 4)
typedef struct { mach_msg_bits_t msgh_bits; mach_msg_size_t msgh_size; mach_port_t msgh_remote_port, msgh_local_port; mach_port_name_t msgh_voucher_port; mach_msg_id_t msgh_id; } mach_msg_header_t;
typedef struct { mach_msg_size_t msgh_descriptor_count; } mach_msg_body_t;
typedef struct { mach_port_t name; mach_msg_size_t pad1; unsigned pad2 : 16; mach_msg_type_name_t disposition : 8; mach_msg_descriptor_type_t type : 8; } mach_msg_port_descriptor_t;
typedef struct { void *address; boolean_t deallocate : 8; mach_msg_copy_options_t copy : 8; unsigned pad1 : 8; mach_msg_descriptor_type_t type : 8; mach_msg_size_t size; } mach_msg_ool_descriptor_t;
typedef struct { unsigned val[2]; } security_token_t;
typedef struct { unsigned val[8]; } audit_token_t;
typedef struct { mach_msg_trailer_type_t msgh_trailer_type; mach_msg_trailer_size_t msgh_trailer_size; } mach_msg_trailer_t;
typedef struct { mach_msg_trailer_type_t msgh_trailer_type; mach_msg_trailer_size_t msgh_trailer_size; mach_port_seqno_t msgh_seqno; security_token_t msgh_sender; audit_token_t msgh_audit; } mach_msg_audit_trailer_t;
typedef struct { mach_msg_trailer_type_t msgh_trailer_type; mach_msg_trailer_size_t msgh_trailer_size; mach_port_seqno_t msgh_seqno; security_token_t msgh_sender; audit_token_t msgh_audit; uint64_t msgh_context; int msgh_ad; mach_port_name_t msgh_labels; } mach_msg_max_trailer_t;
typedef struct { unsigned char mig_vers, if_vers, reserved1, mig_encoding, int_rep, char_rep, float_rep, reserved2; } NDR_record_t;
#pragma pack(pop)
extern mach_port_t mach_task_self_, bootstrap_port; extern NDR_record_t NDR_record;
#define mach_task_self() mach_task_self_
mach_msg_return_t mach_msg(mach_msg_header_t *, mach_msg_option_t, mach_msg_size_t, mach_msg_size_t, mach_port_name_t, mach_msg_timeout_t, mach_port_name_t);
kern_return_t mach_port_allocate(task_t, mach_port_right_t, mach_port_name_t *), mach_port_deallocate(task_t, mach_port_name_t),
    mach_port_mod_refs(task_t, mach_port_name_t, mach_port_right_t, mach_port_delta_t), mach_port_move_member(task_t, mach_port_name_t, mach_port_name_t),
    mach_port_insert_right(task_t, mach_port_name_t, mach_port_t, mach_msg_type_name_t),
    mach_port_request_notification(task_t, mach_port_name_t, mach_msg_id_t, unsigned, mach_port_t, mach_msg_type_name_t, mach_port_t *),
    task_get_special_port(task_t, int, mach_port_t *);
const char *mach_error_string(kern_return_t);
