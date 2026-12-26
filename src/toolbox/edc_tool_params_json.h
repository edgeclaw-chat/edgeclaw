#ifndef __EDC_TOOL_PARAMS_JSON_H__
#define __EDC_TOOL_PARAMS_JSON_H__

#include "edc_tools.h"
#include <stdbool.h>

/* 解析标准 JSON Schema 对象（edc_param_type_to_json 的输出格式）为
 * struct edc_tool_param 链表，供 edc_tool_to_schema() 生成模型 schema 及
 * edc_tool_validate_params() 做运行时参数校验。
 * 失败返回 NULL 并写日志；context 用于定位错误来源（如插件路径或工具名）。 */
struct edc_tool_param *edc_tool_params_from_json(const char *json_schema, const char *context);

/* 以 JSON Schema 字符串声明参数并构造 tool；等价于
 * edc_tool_new(name, desc, edc_tool_params_from_json(json_schema, name), exec)。
 * 失败返回 NULL 并写日志。 */
struct edc_tool *edc_tool_new_json(const char *name, const char *desc, const char *json_schema,
                                   edc_tool_exec_async_fn exec);

#endif
