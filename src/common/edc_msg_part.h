#ifndef EDC_MSG_PART_H
#define EDC_MSG_PART_H

#include "sds.h"
#include <stdbool.h>

enum edc_msg_role
{
    EDC_MSG_USER = 0,
    EDC_MSG_SYSTEM = 1,
};

struct edc_msg_part
{
    enum edc_msg_role role;
    bool synthetic;
    sds content;
};

#endif
