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

#include "private.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

#if !defined(CHEF_ON_WINDOWS)
#include <dirent.h>
#include <sys/stat.h>
#endif

static const char* __python_executable(void)
{
#if defined(CHEF_ON_WINDOWS)
    return "python";
#else
    return "python3";
#endif
}

static int __validate_relative_or_logical_prefix(const char* prefix)
{
    if (prefix == NULL || prefix[0] == '\0') {
        errno = EINVAL;
        return -1;
    }

    for (const char* p = prefix; *p != '\0';) {
        const char* end;

        while (*p == '/' || *p == '\\') {
            p++;
        }

        end = p;
        while (*end != '\0' && *end != '/' && *end != '\\') {
            end++;
        }

        if (end - p == 2 && p[0] == '.' && p[1] == '.') {
            errno = EINVAL;
            return -1;
        }

        p = end;
    }
    return 0;
}

static int __env_is_set(struct oven_backend_data* data, const char* key)
{
    struct list_item* item;

    if (data->environment == NULL) {
        return 0;
    }

    list_foreach(data->environment, item) {
        struct chef_keypair_item* pair = (struct chef_keypair_item*)item;

        if (strcmp(pair->key, key) == 0) {
            return 1;
        }
    }
    return 0;
}

static int __add_override_if_unset(
    struct oven_backend_data* data,
    struct list*              overrides,
    struct chef_keypair_item* item,
    const char*               key,
    const char*               value)
{
    if (__env_is_set(data, key)) {
        return 0;
    }

    item->key = key;
    item->value = value;
    list_add(overrides, &item->list_header);
    return 0;
}

#if !defined(CHEF_ON_WINDOWS)
static int __ensure_writable_tree(const char* path)
{
    struct stat st;
    DIR*        dir;
    struct dirent* entry;

    if (lstat(path, &st) != 0) {
        return -1;
    }

    if (S_ISLNK(st.st_mode)) {
        return 0;
    }

    if (S_ISDIR(st.st_mode)) {
        if ((st.st_mode & 0700u) != 0700u) {
            if (chmod(path, (st.st_mode & 07777u) | 0700u) != 0) {
                return -1;
            }
        }

        dir = opendir(path);
        if (dir == NULL) {
            return -1;
        }

        while ((entry = readdir(dir)) != NULL) {
            char* child;
            int   status;

            if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
                continue;
            }

            child = strpathcombine(path, entry->d_name);
            if (child == NULL) {
                closedir(dir);
                return -1;
            }

            status = __ensure_writable_tree(child);
            free(child);
            if (status != 0) {
                closedir(dir);
                return -1;
            }
        }

        closedir(dir);
    } else if ((st.st_mode & 0200u) == 0) {
        if (chmod(path, (st.st_mode & 07777u) | 0200u) != 0) {
            return -1;
        }
    }
    return 0;
}
#else
static int __ensure_writable_tree(const char* path)
{
    (void)path;
    return 0;
}
#endif

static int __remove_build_subdir(const char* buildRoot, const char* name)
{
    char* path;
    int   status;

    path = strpathcombine(buildRoot, name);
    if (path == NULL) {
        return -1;
    }

    // Make read-only copied entries removable before recursive deletion.
    (void)__ensure_writable_tree(path);

    status = platform_rmdir(path);
    if (status != 0 && errno == ENOENT) {
        status = 0;
    }

    free(path);
    return status;
}

static char* __stage_source(struct oven_backend_data* data)
{
    char* resolvedSource = NULL;
    char* stagedSource = NULL;

    resolvedSource = platform_abspath(data->paths.source);
    if (resolvedSource == NULL) {
        return NULL;
    }

    stagedSource = strpathcombine(data->paths.build, "src");
    if (stagedSource == NULL) {
        free(resolvedSource);
        return NULL;
    }

    if (__remove_build_subdir(data->paths.build, "src") != 0) {
        goto error;
    }

    if (platform_copydir(resolvedSource, stagedSource) != 0) {
        goto error;
    }

    if (__ensure_writable_tree(stagedSource) != 0) {
        goto error;
    }

    free(resolvedSource);
    return stagedSource;

error:
    free(resolvedSource);
    free(stagedSource);
    return NULL;
}

static int __replace_option_path(
    struct backend_args* args,
    size_t               index,
    const char*          prefix,
    const char*          installRoot,
    const char*          value)
{
    struct backend_args replacement = { 0 };
    char*               staged;
    int                 status;

    staged = backend_install_prefix(installRoot, value);
    if (staged == NULL) {
        return -1;
    }

    status = backend_args_pair(&replacement, prefix, staged);
    free(staged);
    if (status != 0) {
        backend_args_destroy(&replacement);
        return -1;
    }

    free(args->values[index]);
    args->values[index] = replacement.values[0];
    free(replacement.values);
    return 0;
}

static int __build_install_args(
    struct oven_backend_data* data,
    const char*               stagedSource,
    struct backend_args*      args)
{
    struct backend_args userArgs = { 0 };
    int                 hasRoot = 0;
    int                 hasPrefix = 0;
    int                 hasTarget = 0;
    int                 hasIsolationChoice = 0;
    int                 hasNoDeps = 0;
    int                 hasIgnoreInstalled = 0;
    int                 status = -1;

    if (backend_args_parse(&userArgs, data->arguments) != 0) {
        goto cleanup;
    }

    for (size_t i = 0; i < userArgs.count; i++) {
        const char* arg = userArgs.values[i];

        if (strcmp(arg, "--root") == 0) {
            if (++i == userArgs.count) {
                errno = EINVAL;
                goto cleanup;
            }
            if (__replace_option_path(&userArgs, i, "", data->paths.install, userArgs.values[i]) != 0) {
                goto cleanup;
            }
            hasRoot = 1;
        } else if (strncmp(arg, "--root=", 7) == 0) {
            if (__replace_option_path(&userArgs, i, "--root=", data->paths.install, arg + 7) != 0) {
                goto cleanup;
            }
            hasRoot = 1;
        } else if (strcmp(arg, "--prefix") == 0) {
            if (++i == userArgs.count) {
                errno = EINVAL;
                goto cleanup;
            }
            if (__validate_relative_or_logical_prefix(userArgs.values[i]) != 0) {
                goto cleanup;
            }
            hasPrefix = 1;
        } else if (strncmp(arg, "--prefix=", 9) == 0) {
            if (__validate_relative_or_logical_prefix(arg + 9) != 0) {
                goto cleanup;
            }
            hasPrefix = 1;
        } else if (strcmp(arg, "--target") == 0 || strcmp(arg, "-t") == 0) {
            if (++i == userArgs.count) {
                errno = EINVAL;
                goto cleanup;
            }
            if (__replace_option_path(&userArgs, i, "", data->paths.install, userArgs.values[i]) != 0) {
                goto cleanup;
            }
            hasTarget = 1;
        } else if (strncmp(arg, "--target=", 9) == 0) {
            if (__replace_option_path(&userArgs, i, "--target=", data->paths.install, arg + 9) != 0) {
                goto cleanup;
            }
            hasTarget = 1;
        } else if (strcmp(arg, "--no-build-isolation") == 0 || strcmp(arg, "--build-isolation") == 0) {
            hasIsolationChoice = 1;
        } else if (strcmp(arg, "--no-deps") == 0) {
            hasNoDeps = 1;
        } else if (strcmp(arg, "--ignore-installed") == 0 || strcmp(arg, "-I") == 0) {
            hasIgnoreInstalled = 1;
        }
    }

    if (hasTarget && (hasRoot || hasPrefix)) {
        errno = EINVAL;
        goto cleanup;
    }

    if (backend_args_add(args, "-m") != 0 ||
        backend_args_add(args, "pip") != 0 ||
        backend_args_add(args, "install") != 0) {
        goto cleanup;
    }

    if (!hasIsolationChoice && backend_args_add(args, "--no-build-isolation") != 0) {
        goto cleanup;
    }
    if (!hasNoDeps && backend_args_add(args, "--no-deps") != 0) {
        goto cleanup;
    }
    if (!hasIgnoreInstalled && backend_args_add(args, "--ignore-installed") != 0) {
        goto cleanup;
    }

    if (!hasTarget) {
        if (!hasRoot && backend_args_pair(args, "--root=", data->paths.install) != 0) {
            goto cleanup;
        }
        if (!hasPrefix) {
            const char* defaultPrefix = backend_default_prefix(data->platform.target_platform, "/usr");

            if (defaultPrefix[0] != '\0' &&
                backend_args_pair(args, "--prefix=", defaultPrefix) != 0) {
                goto cleanup;
            }
        }
    }

    for (size_t i = 0; i < userArgs.count; i++) {
        if (backend_args_add(args, userArgs.values[i]) != 0) {
            goto cleanup;
        }
    }

    if (backend_args_add(args, stagedSource) != 0) {
        goto cleanup;
    }

    status = 0;

cleanup:
    backend_args_destroy(&userArgs);
    return status;
}

int python_build_main(struct oven_backend_data* data, union chef_backend_options* options)
{
    struct backend_args      args = { 0 };
    struct list              overrides = { 0 };
    struct chef_keypair_item breakSystem = { 0 };
    struct chef_keypair_item noVersionCheck = { 0 };
    struct chef_keypair_item noBytecode = { 0 };
    struct chef_keypair_item cacheDirEnv = { 0 };
    struct chef_keypair_item tmpDirEnv = { 0 };
    char*                    stagedSource = NULL;
    char*                    cacheDir = NULL;
    char*                    tmpDir = NULL;
    int                      status = -1;
    (void)options;

    if (backend_validate(data) != 0) {
        return -1;
    }

    stagedSource = __stage_source(data);
    if (stagedSource == NULL) {
        goto cleanup;
    }

    if (__build_install_args(data, stagedSource, &args) != 0) {
        goto cleanup;
    }

    cacheDir = strpathcombine(data->paths.build, "pip-cache");
    tmpDir = strpathcombine(data->paths.build, "tmp");
    if (cacheDir == NULL || tmpDir == NULL ||
        platform_mkdir(cacheDir) != 0 || platform_mkdir(tmpDir) != 0) {
        goto cleanup;
    }

    __add_override_if_unset(data, &overrides, &breakSystem, "PIP_BREAK_SYSTEM_PACKAGES", "1");
    __add_override_if_unset(data, &overrides, &noVersionCheck, "PIP_DISABLE_PIP_VERSION_CHECK", "1");
    __add_override_if_unset(data, &overrides, &noBytecode, "PYTHONDONTWRITEBYTECODE", "1");
    __add_override_if_unset(data, &overrides, &cacheDirEnv, "PIP_CACHE_DIR", cacheDir);
    __add_override_if_unset(data, &overrides, &tmpDirEnv, "TMPDIR", tmpDir);

    status = backend_run(data, __python_executable(), &args, data->paths.build, &overrides);

cleanup:
    free(tmpDir);
    free(cacheDir);
    free(stagedSource);
    backend_args_destroy(&args);
    return status;
}

int python_clean_main(struct oven_backend_data* data, union chef_backend_options* options)
{
    (void)options;

    if (backend_validate(data) != 0) {
        return -1;
    }

    if (__remove_build_subdir(data->paths.build, "src") != 0 ||
        __remove_build_subdir(data->paths.build, "pip-cache") != 0 ||
        __remove_build_subdir(data->paths.build, "tmp") != 0) {
        return -1;
    }
    return 0;
}
