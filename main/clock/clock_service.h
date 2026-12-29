#pragma once
#include <stdbool.h>
#include <time.h>

/* Reject unset clocks and clearly impossible values. This is a plausibility
 * test, not proof that a specific time source has synchronized this boot. */
static inline bool clock_service_valid(time_t epoch)
{
    return epoch >= 1704067200LL && epoch < 4102444800LL; /* 2024 through 2099 */
}

void clock_service_init(void);
void clock_service_start(void);
