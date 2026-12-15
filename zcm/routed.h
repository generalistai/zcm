#ifndef _ZCM_ROUTED_H
#define _ZCM_ROUTED_H

#include "zcm/zcm.h"
#include "zcm/url.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct zcm_routed zcm_routed_t;

int zcm_routed_try_create(zcm_routed_t** zcm, zcm_t* z, zcm_url_t* url, char** opt_errmsg);
void zcm_routed_destroy(zcm_routed_t* zcm);

int zcm_routed_publish(zcm_routed_t* zcm, const char* channel,
                       const uint8_t* data, uint32_t len);

zcm_sub_t* zcm_routed_subscribe(zcm_routed_t* zcm, const char* channel,
                                zcm_msg_handler_t cb, void* usr);
int zcm_routed_subscribe_ex(zcm_routed_t* zcm, const char* channel,
                            zcm_msg_handler_t cb, void* usr, zcm_sub_t** sub, bool block);
int zcm_routed_unsubscribe(zcm_routed_t* zcm, zcm_sub_t* sub);

void zcm_routed_flush(zcm_routed_t* zcm);
void zcm_routed_run(zcm_routed_t* zcm);
void zcm_routed_start(zcm_routed_t* zcm);
void zcm_routed_stop(zcm_routed_t* zcm);
void zcm_routed_pause(zcm_routed_t* zcm);
void zcm_routed_resume(zcm_routed_t* zcm);
int  zcm_routed_handle(zcm_routed_t* zcm);
int  zcm_routed_handle_nonblock(zcm_routed_t* zcm);
void zcm_routed_set_queue_size(zcm_routed_t* zcm, uint32_t numMsgs);
int  zcm_routed_query_drops(zcm_routed_t* zcm, uint64_t* out_drops);
int  zcm_routed_write_topology(zcm_routed_t* zcm, const char* name);

zcm_sub_t* zcm_routed_try_subscribe(zcm_routed_t* zcm, const char* channel,
                                    zcm_msg_handler_t cb, void* usr);
int zcm_routed_try_unsubscribe(zcm_routed_t* zcm, zcm_sub_t* sub);
int zcm_routed_try_flush(zcm_routed_t* zcm);
int zcm_routed_try_stop(zcm_routed_t* zcm);
int zcm_routed_try_set_queue_size(zcm_routed_t* zcm, uint32_t numMsgs);

#ifdef __cplusplus
}
#endif

#endif /* _ZCM_ROUTED_H */
