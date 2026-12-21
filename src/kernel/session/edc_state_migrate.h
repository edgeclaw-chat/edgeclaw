#ifndef EDC_STATE_MIGRATE_H
#define EDC_STATE_MIGRATE_H

#include <stdbool.h>
#include <stddef.h>

struct sqlite3;

struct edc_migration
{
    int from;
    bool (*step)(struct sqlite3 *db, char *err, size_t err_cap);
    bool (*verify)(struct sqlite3 *db, char *err, size_t err_cap);
};

const struct edc_migration *edc_migrations(void);

const struct edc_migration *edc_migration_find(int from);

int edc_migration_lowest_version(void);

bool edc_migrate_run(struct sqlite3 *db, const char *db_path, int from, char *err,
                     size_t err_cap);

bool edc_migrate_run_with(struct sqlite3 *db, const char *db_path, int from,
                          const struct edc_migration *registry, int target, char *err,
                          size_t err_cap);

#endif
