#ifndef EDC_ATTR_H
#define EDC_ATTR_H

#if defined(__GNUC__) || defined(__clang__)
#define EDC_PRINTF(fmt_idx, arg_idx) __attribute__((format(printf, fmt_idx, arg_idx)))
#define EDC_NORETURN                 __attribute__((noreturn))
#define EDC_UNUSED                   __attribute__((unused))
#else
#define EDC_PRINTF(fmt_idx, arg_idx)
#define EDC_NORETURN
#define EDC_UNUSED
#endif

#endif /* EDC_ATTR_H */
