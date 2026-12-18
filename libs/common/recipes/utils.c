/**
 * Copyright, Philip Meulengracht
 *
 * This program is free software : you can redistribute it and / or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation ? , either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program. If not, see <http://www.gnu.org/licenses/>.
 * 
 */

#include <ctype.h>
#include <chef/platform.h>
#include <chef/recipe.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <vlog.h>

#define __MIN(a, b) (((a) < (b)) ? (a) : (b))

int recipe_parse_platform_toolchain(const char* toolchain, char** ingredient, char** channel, char** version)
{
    const char* split;
    char        name[128] = { 0 };
    char        verr[128] = { 0 };
    
    split = strchr(toolchain, '=');
    if (split == NULL) {
        *ingredient = platform_strdup(toolchain);
        *channel = platform_strdup("stable");
        *version = NULL;
        return 0;
    }

    strncpy(&name[0], toolchain, __MIN((split - toolchain), sizeof(name)));
    strncpy(&verr[0], split+1, sizeof(verr));

    *ingredient = platform_strdup(&name[0]);
    // If the first character is a digit, assume version, installing by version
    // always tracks stable
    if (isdigit(verr[0])) {
        *channel = platform_strdup("stable");
        *version = platform_strdup(&verr[0]);
    } else {
        *channel = platform_strdup(&verr[0]);
        *version = NULL;
    }
    return 0;
}

struct recipe_platform* recipe_find_platform(struct recipe* recipe, const char* platform)
{
    struct list_item* i;

    if (recipe == NULL || platform == NULL) {
        errno = EINVAL;
        return NULL;
    }

    list_foreach(&recipe->platforms, i) {
        if (strcmp(((struct recipe_platform*)i)->name, platform) == 0) {
            return (struct recipe_platform*)i;
        }
    }

    errno = ENOENT;
    return NULL;
}

const char* recipe_find_platform_toolchain(struct recipe* recipe, const char* platform)
{
    struct recipe_platform* entry = recipe_find_platform(recipe, platform);
    return entry != NULL ? entry->toolchain : NULL;
}

struct recipe_platform* recipe_find_build_platform(
    struct recipe* recipe,
    const char*    hostPlatform,
    const char*    targetPlatform)
{
    struct list_item* item;

    if (recipe == NULL) {
        errno = EINVAL;
        return NULL;
    }

    list_foreach(&recipe->platforms, item) {
        struct recipe_platform* entry = (struct recipe_platform*)item;
        const char* target = entry->target != NULL ? entry->target : entry->name;

        if ((hostPlatform == NULL || strcmp(entry->name, hostPlatform) == 0) &&
            (targetPlatform == NULL || strcmp(target, targetPlatform) == 0)) {
            return entry;
        }
    }
    errno = ENOENT;
    return NULL;
}

static int __add_string_to_list(const char* str, struct list* out)
{
    struct list_item_string* item = malloc(sizeof(struct list_item_string));
    if (item == NULL) {
        return -1;
    }
    item->value = str;
    list_add(out, &item->list_header);
    return 0;
}

static int __platform_supports_architecture(struct recipe_platform* platform, const char* architecture)
{
    struct list_item* item;

    if (platform->archs.count == 0) {
        return 1;
    }
    list_foreach(&platform->archs, item) {
        if (strcmp(((struct list_item_string*)item)->value, architecture) == 0) {
            return 1;
        }
    }
    return 0;
}

static int __determine_recipe_target(
    struct recipe* recipe,
    const char*    hostPlatform,
    const char**   platformOverride,
    struct list*   archOverrides)
{
    struct recipe_platform* platform;
    struct list_item*       i;

    platform = recipe_find_build_platform(recipe, hostPlatform, *platformOverride);
    if (platform == NULL) {
        VLOG_ERROR("recipe", "__determine_recipe_target: no build setup for host %s and target %s\n",
            hostPlatform != NULL ? hostPlatform : "(remote)",
            *platformOverride != NULL ? *platformOverride : "(default)");
        return -1;
    }
    *platformOverride = platform->target != NULL ? platform->target : platform->name;

    list_foreach(archOverrides, i) {
        const char*       arch = ((struct list_item_string*)i)->value;
        int               resolved = __platform_supports_architecture(platform, arch);

        // Remote architecture requests may be handled by different worker hosts.
        if (!resolved && hostPlatform == NULL) {
            struct list_item* j;
            list_foreach(&recipe->platforms, j) {
                struct recipe_platform* candidate = (struct recipe_platform*)j;
                const char* target = candidate->target != NULL ? candidate->target : candidate->name;
                if (strcmp(target, *platformOverride) == 0 &&
                    __platform_supports_architecture(candidate, arch)) {
                    resolved = 1;
                    break;
                }
            }
        }

        if (!resolved) {
            errno = EINVAL;
            VLOG_ERROR("recipe", "__determine_recipe_target: architecture %s is not supported for target %s\n",
                arch, *platformOverride);
            return -1;
        }
    }
    return 0;
}

int recipe_ensure_target(struct recipe* recipe, const char* hostPlatform, const char** expectedPlatform, struct list* expectedArchs)
{
    if (recipe == NULL || expectedPlatform == NULL || expectedArchs == NULL) {
        errno = EINVAL;
        VLOG_ERROR("recipe", "recipe_ensure_target: invalid target selection arguments\n");
        return -1;
    }
    // if no archs are provided, we can immediately default to the
    // host arch, since we cannot guess a cross-compile target
    if (expectedArchs->count == 0) {
        int status = __add_string_to_list(CHEF_ARCHITECTURE_STR, expectedArchs);
        if (status) {
            VLOG_ERROR("recipe", "failed to allocate memory for architecture target\n");
            return status;
        }
    }

    // next, let's check if there are any constraints provided by
    // recipe in terms of platform/arch setup
    if (recipe->platforms.count > 0) {
        return __determine_recipe_target(recipe, hostPlatform, expectedPlatform, expectedArchs);
    }

    // if no platform is still not set, then we can default to host. this will
    // happen if no cross-compilation setup is set in the recipe.
    if (*expectedPlatform == NULL) {
        // no platform override, we default to host
        *expectedPlatform = hostPlatform != NULL ? hostPlatform : CHEF_PLATFORM_STR;
    }
    return 0;
}

int recipe_parse_part_step(const char* str, char** part, char** step)
{
    const char* split;

    if (str == NULL) {
        *part = NULL;
        *step = NULL;
        return 0;
    }

    split = strchr(str, '/');
    if (split == NULL) {
        *part = platform_strdup(str);
        if (*part == NULL) {
            return -1;
        }
        return 0;
    }
    *part = platform_strndup(str, (size_t)(split - str));
    *step = platform_strdup(split + 1);
    if (*part == NULL || *step == NULL) {
        free(*part);
        return -1;
    }
    return 0;
}

// Default runtime platform bases for each platform supported
static const char* __default_platform_base(const char* platform)
{
    if (strcmp(platform, "linux") == 0) {
        return "ubuntu:26";
    } else if (strcmp(platform, "windows") == 0) {
        return "windows:servercore-ltsc2022";
    } else if (strcmp(platform, "macos") == 0) {
        return "macos:latest";
    }
    return platform;
}

const char* recipe_build_base(struct recipe* recipe, const char* hostPlatform, const char* targetPlatform)
{
    struct recipe_platform* platform;

    if (recipe == NULL || hostPlatform == NULL) {
        errno = EINVAL;
        return NULL;
    }
    if (recipe->platforms.count == 0) {
        return __default_platform_base(hostPlatform);
    }
    platform = recipe_find_build_platform(recipe, hostPlatform, targetPlatform);
    if (platform == NULL) {
        return NULL;
    }
    return platform->base != NULL ? platform->base : __default_platform_base(platform->name);
}

static const char* __platform_base_for(struct recipe* recipe, const char* platform)
{
    struct list_item* i;
    if (recipe->platforms.count == 0) {
        return __default_platform_base(platform);
    }

    // iterate and find the one matching the requested platform
    list_foreach(&recipe->platforms, i) {
        struct recipe_platform* recipe_platform = (struct recipe_platform*)i;
        if (strcmp(recipe_platform->name, platform) == 0 &&
            (recipe_platform->target == NULL || strcmp(recipe_platform->target, platform) == 0)) {
            return recipe_platform->base != NULL ? recipe_platform->base : __default_platform_base(platform);
        }
    }
    return __default_platform_base(platform);
}

const char* recipe_platform_base(struct recipe* recipe, const char* platform)
{
    const char* pl = platform ? platform : CHEF_PLATFORM_STR;
    return __platform_base_for(recipe, pl);
}

static int __add_maybe_package(struct recipe* recipe, const char* package)
{
    struct list_item_string* pkg;
    struct list_item* i;

    list_foreach(&recipe->environment.host.packages, i) {
        pkg = (struct list_item_string*)i;
        if (!strcmp(pkg->value, package)) {
            return 0;
        }
    }

    // not found, add it
    pkg = calloc(1, sizeof(struct list_item_string));
    if (pkg == NULL) {
        return -1;
    }
    
    pkg->value = platform_strdup(package);
    if (pkg->value == NULL) {
        free(pkg);
        return -1;
    }

    list_add(&recipe->environment.host.packages, &pkg->list_header);
    return 0;
}

static struct __implicit_mapping {
    const char* host_platform;
    const char* package;
    const char* ingredient;
} g_implicit_mappings[] = {
    { "linux", "cmake", "cmake" },
    { "linux", "meson", "meson" },
    { "linux", "ninja-build", "ninja" },
    { NULL, NULL, NULL }
};

static struct __implicit_packages {
    const char*  host_platform;
    const char*  system;
    const char** packages;
} g_implicit_packages[] = {
    { "linux", "cmake", (const char*[]){"build-essential", "cmake", NULL} },
    { "linux", "ninja", (const char*[]){"build-essential", "ninja-build", NULL} },
    { "linux", "python", (const char*[]){"build-essential", "python3", "python3-pip", "python3-setuptools", "python3-wheel", "python-is-python3", NULL} },
    { "linux", "meson", (const char*[]){"build-essential", "python3", "ninja-build", "meson", NULL} },
    { NULL, NULL, NULL }
};

static int __has_host_ingredient(struct recipe* recipe, const char* name)
{
    struct list_item* item;

    list_foreach(&recipe->environment.host.ingredients, item) {
        struct recipe_ingredient* ing = (struct recipe_ingredient*)item;
        const char*               pkgName;

        if (ing->name == NULL) {
            continue;
        }
        if (strcmp(ing->name, name) == 0) {
            return 1;
        }

        // Match publisher/package names by their package component.
        pkgName = strrchr(ing->name, '/');
        if (pkgName != NULL && strcmp(pkgName + 1, name) == 0) {
            return 1;
        }
    }
    return 0;
}

static int __is_provided_by_host_ingredient(struct recipe* recipe, const char* hostPlatform, const char* package)
{
    for (struct __implicit_mapping* m = g_implicit_mappings; m->host_platform != NULL; ++m) {
        if (!strcmp(m->host_platform, hostPlatform) && !strcmp(m->package, package)) {
            if (__has_host_ingredient(recipe, m->ingredient)) {
                return 1;
            }
        }
    }
    return 0;
}

static int __discover_implicit_packages(struct recipe* recipe)
{
    struct list_item* i, *j;
    int               status;

    // handle implicit packages for parts
    list_foreach(&recipe->parts, i) {
        struct recipe_part* part = (struct recipe_part*)i;

        // check source
        switch (part->source.type) {
            case RECIPE_PART_SOURCE_TYPE_GIT: {
                status = __add_maybe_package(recipe, "git");
                if (status) {
                    return -1;
                }
            } break;

            default:
                break;
        }

        // handle implicit packages for steps
        list_foreach(&part->steps, j) {
            struct recipe_step* step = (struct recipe_step*)j;

            // if there is no system, skip
            if (step->system == NULL) {
                continue;
            }

            for (struct __implicit_packages* p = g_implicit_packages; p->host_platform != NULL; ++p) {
                if (!strcmp(p->host_platform, CHEF_PLATFORM_STR) && !strcmp(p->system, step->system)) {
                    for (const char** pkg = p->packages; *pkg != NULL; ++pkg) {
                        if (__is_provided_by_host_ingredient(recipe, CHEF_PLATFORM_STR, *pkg)) {
                            continue;
                        }
                        status = __add_maybe_package(recipe, *pkg);
                        if (status) {
                            return -1;
                        }
                    }
                }
            }
        }
    }
    return 0;
}

int recipe_postprocess(struct recipe* recipe)
{
    int status;

    status = __discover_implicit_packages(recipe);
    if (status) {
        return status;
    }

    return 0;
}
