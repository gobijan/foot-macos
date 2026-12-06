#pragma once

/*
 * The skill for coding agents (agents/SKILL.md), written for those
 * that are on this machine: foot > Set Up foot for Agents… (agents.m)
 * on the Mac, `foot @ skill --install` anywhere (control-client.c: on
 * a server, that's footd).
 *
 * Claude Code reads its skills in ~/.claude/skills; Codex, opencode
 * and Pi in ~/.agents/skills. Nothing else of theirs is touched: no
 * settings, no hooks. A skill named foot that isn't this one is left
 * alone.
 *
 * $FOOT_AGENTS_HOME: the folder they're looked for in instead of the
 * home directory (tests).
 */

#include <stddef.h>

#define AGENTS_MAX 4

struct agents_set_up {
    /* The agents' names: those that have the skill now, ... */
    const char *ready[AGENTS_MAX];
    size_t ready_count;

    /* ... those with a skill named foot that isn't this one, ... */
    const char *foreign[AGENTS_MAX];
    size_t foreign_count;

    /* ... and those it couldn't be written for */
    const char *failed[AGENTS_MAX];
    size_t failed_count;

    /* The folders that were written (malloc:ed; "~/..." in the home directory) */
    char *where[2];
    size_t where_count;
};

void agents_install(struct agents_set_up *result);
void agents_install_free(struct agents_set_up *result);
