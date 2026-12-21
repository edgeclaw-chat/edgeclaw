#ifndef EDC_LIST_H
#define EDC_LIST_H

#define EDC_LL_APPEND2(type, head, add, field)                                                 \
    do                                                                                         \
    {                                                                                          \
        type *_edc_add_ = (add);                                     \
        type *_edc_cursor_;                                                                    \
        _edc_add_->field = NULL;                                                               \
        if (head)                                                                              \
        {                                                                                      \
            _edc_cursor_ = (head);                                                             \
            while (_edc_cursor_->field)                                                        \
            {                                                                                  \
                _edc_cursor_ = _edc_cursor_->field;                                            \
            }                                                                                  \
            _edc_cursor_->field = _edc_add_;                                                   \
        }                                                                                      \
        else                                                                                   \
        {                                                                                      \
            (head) = _edc_add_;                                                                \
        }                                                                                      \
    } while (0)

#define EDC_LL_APPEND(type, head, add) EDC_LL_APPEND2(type, head, add, next)

#endif /* EDC_LIST_H */
