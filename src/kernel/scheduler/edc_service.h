#ifndef __BC_SERVICE_H__
#define __BC_SERVICE_H__

#include <stdbool.h>
#include <stdint.h>

struct edc_scheduler;

struct edc_service;

typedef void (*edc_service_tick_fn)(struct edc_service *svc, void *ud);

struct edc_service
{
    char *name;
    uint64_t interval_ms;
    uint64_t next_due_ms;
    edc_service_tick_fn on_tick;
    void *ud;
    struct edc_service *next;
};

#define EDC_SERVICE_MIN_INTERVAL_MS 1000

#define EDC_SERVICE_MAX_SLEEP_MS (60 * 1000)

extern struct edc_service *edc_service_register(struct edc_scheduler *sched, const char *name, uint64_t interval_ms,
                                                edc_service_tick_fn on_tick, void *ud);
extern struct edc_service *edc_service_find(struct edc_scheduler *sched, const char *name);

extern void edc_service_unregister(struct edc_scheduler *sched, const char *name);

extern void edc_service_set_interval(struct edc_scheduler *sched, struct edc_service *svc, uint64_t interval_ms);

extern void edc_services_pump(struct edc_scheduler *sched, uint64_t now_ms);

extern uint64_t edc_services_next_delay_ms(struct edc_scheduler *sched);

extern void edc_services_close(struct edc_scheduler *sched);

#endif
