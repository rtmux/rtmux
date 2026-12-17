/*
 * RTMux is freely redistributable under the Apache License. See the file
 * "LICENSE" for information on usage and redistribution of this file.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <startup.h>
#include <startup-api.h>

/* Offset of the type_index string in typed_strings, or -1. */
int find_typed_string(int type_index)
{
    char *p = lsp.typed_strings.p->data;
    unsigned i;
    unsigned type;

    i = 0;
    for (;;) {
        type = *(uint32_t *) &p[i];
        if (type == type_index)
            return (int) i;
        if (type == _CS_NONE)
            return -1;
        i += sizeof(uint32_t);
        i += (unsigned) (strlen(&p[i]) + 1);
        i = (unsigned) ROUND(i, sizeof(uint32_t));
    }
}

/* Remove the type_index string; 1 if it was present, else 0. */
int del_typed_string(int type_index)
{
    char *p = lsp.typed_strings.p->data;
    int i;
    int j;
    int end;

    i = find_typed_string(type_index);
    if (i < 0)
        return 0;
    j = (int) ((unsigned) i + strlen(&p[(unsigned) i + sizeof(uint32_t)]) + 1);
    j = (int) ROUND((unsigned) j, sizeof(uint32_t));
    end = find_typed_string(_CS_NONE);
    while (j < end) {
        p[i++] = p[j++];
    }
    while (i < j) {
        p[i++] = 0;
    }
    return 1;
}

/* Set the type_index string to name; returns its offset. */
unsigned add_typed_string(int type_index, const char *name)
{
    char *p = lsp.typed_strings.p->data;
    unsigned i;
    unsigned len;
    unsigned spare;
    unsigned need;

    del_typed_string(type_index);
    i = (unsigned) find_typed_string(_CS_NONE);
    len = (unsigned) (strlen(name) + 1);
    len = (unsigned) ROUND(len, sizeof(uint32_t));
    need = (unsigned) (len + 2 * sizeof(uint32_t));
    spare = lsp.typed_strings.size - i;
    if (spare < need) {
        grow_syspage_section(&lsp.typed_strings, need - spare);
    }
    *(uint32_t *) &p[i] = (uint32_t) type_index;
    strcpy(&p[i + sizeof(uint32_t)], name);
    return i;
}

/* Add name to the syspage string pool; returns its offset. */
unsigned add_string(const char *name)
{
    char *p = lsp.strings.p->data;
    char *str;
    size_t len;
    unsigned i, spare;

    i = 0;
    for (;;) {
        str = &p[i];
        if (*str == '\0')
            break;
        if (!strcmp(name, str))
            return i;
        i += (unsigned) (strlen(str) + 1);
    }
    len = strlen(name) + 2;
    spare = lsp.strings.size - i;
    if (len > spare) {
        grow_syspage_section(&lsp.strings, len - (lsp.strings.size - i));
    }
    strcpy(str, name);
    return i;
}
