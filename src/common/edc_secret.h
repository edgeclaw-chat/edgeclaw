#ifndef __BC_SECRET_H__
#define __BC_SECRET_H__

#include "sds.h"
#include <stdbool.h>

#define BC_SECRET_PREFIX "EDGECLAW_ENC:v1:"

#define BC_SECRET_PREFIX_FAMILY "EDGECLAW_ENC:"

bool edc_secret_init(bool confirm_password, const char *edc_home);

bool edc_secret_enable_encryption(const char *edc_home, sds *msg);

void edc_secret_cleanup(void);

sds edc_secret_encrypt(sds plaintext);

sds edc_secret_decrypt(const char *input);

#endif
