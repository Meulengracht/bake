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

#include <chef/environment.h>
#include <chef/ingredient.h>
#include <chef/platform.h>
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vlog.h>

#include "private.h"

static struct oven_backend g_backends[] = {
    //  name       configure          build             clean
    { "autoconf",  configure_main,    make_build_main,  make_clean_main },
    { "autotools", configure_main,    make_build_main,  make_clean_main },
    { "cmake",     cmake_main,        cmake_build_main, cmake_clean_main },
    { "meson",     meson_config_main, meson_build_main, meson_clean_main },
    { "make",      NULL,              make_build_main,  make_clean_main },
    { "ninja",     NULL,              ninja_build_main, ninja_clean_main },
    { "python",    NULL,              python_build_main, python_clean_main },
};

static struct oven_context g_oven = { 0 };
struct oven_context* __oven_instance() { return &g_oven; }

static int __is_relative_toolchain_path(const char* path);
static const char* __get_variable(const char* name, void* context);

int oven_initialize(struct oven_initialize_options* parameters)
{
    VLOG_DEBUG("oven", "oven_initialize()\n");

    if (parameters == NULL) {
        errno = EINVAL;
        return -1;
    }

    // copy relevant paths
    g_oven.paths.project_root = platform_strdup(parameters->paths.project_root);
    g_oven.paths.source_root = platform_strdup(parameters->paths.source_root);
    g_oven.paths.build_root = platform_strdup(parameters->paths.build_root);
    g_oven.paths.install_root = platform_strdup(parameters->paths.install_root);
    g_oven.paths.toolchains_root = platform_strdup(parameters->paths.toolchains_root);
    g_oven.paths.build_ingredients_root = platform_strdup(parameters->paths.build_ingredients_root);
    
    // update oven variables
    g_oven.variables.target_platform = platform_strdup(parameters->target_platform);
    g_oven.variables.target_arch     = platform_strdup(parameters->target_architecture);

    // update oven context
    g_oven.process_environment = parameters->envp;

    // no active recipe
    memset(&g_oven.recipe, 0, sizeof(struct oven_recipe_context));
    return 0;
}

void oven_cleanup(void)
{
    // cleanup paths
    free((void*)g_oven.paths.project_root);
    free((void*)g_oven.paths.source_root);
    free((void*)g_oven.paths.build_root);
    free((void*)g_oven.paths.install_root);
    free((void*)g_oven.paths.toolchains_root);
    free((void*)g_oven.paths.build_ingredients_root);

    // cleanup variables
    free((void*)g_oven.variables.target_platform);
    free((void*)g_oven.variables.target_arch);

    memset(&g_oven, 0, sizeof(struct oven_context));
}

static int __ensure_recipe_dirs(struct oven_recipe_options* options)
{
    if (platform_mkdir(g_oven.recipe.build_root)) {
        VLOG_ERROR("oven", "__ensure_recipe_dirs: failed to create %s\n", g_oven.recipe.build_root);
        return -1;
    }
    return 0;
}

int oven_recipe_start(struct oven_recipe_options* options)
{
    if (options == NULL || options->name == NULL) {
        VLOG_ERROR("oven", "oven_recipe_start: invalid options\n");
        errno = EINVAL;
        return -1;
    }
    VLOG_DEBUG("oven", "oven_recipe_start(name=%s)\n", options->name);
    
    if (g_oven.recipe.name) {
        VLOG_ERROR("oven", "oven_recipe_start: recipe already started\n");
        errno = ENOSYS;
        return -1;
    }
    g_oven.recipe.name = platform_strdup(options->name);

    // construct the recipe paths
    g_oven.recipe.source_root = strpathcombine(g_oven.paths.source_root, options->name);
    g_oven.recipe.build_root = strpathcombine(g_oven.paths.build_root, options->name);

    // build the toolchain path
    if (options->toolchain != NULL) {
        g_oven.recipe.toolchain = strpathcombine(g_oven.paths.toolchains_root, options->toolchain);
        if (g_oven.recipe.toolchain == NULL) {
            goto error;
        }
    }
    if (g_oven.recipe.toolchain != NULL && options->toolchain_config != NULL &&
        options->toolchain_config->root != NULL) {
        if (!__is_relative_toolchain_path(options->toolchain_config->root)) {
            errno = EINVAL;
            goto error;
        }
        char* root = strpathcombine(g_oven.recipe.toolchain, options->toolchain_config->root);
        if (root == NULL) {
            goto error;
        }
        free((void*)g_oven.recipe.toolchain);
        g_oven.recipe.toolchain = root;
    }
    g_oven.recipe.toolchain_config = options->toolchain_config;
    g_oven.recipe.target = options->target;
    if (g_oven.recipe.target != NULL && g_oven.recipe.target->triple != NULL) {
        g_oven.recipe.target_triple = chef_preprocess_text(g_oven.recipe.target->triple,
            __get_variable, NULL);
        if (g_oven.recipe.target_triple == NULL) {
            goto error;
        }
    }

    // create directories, last as it uses the global access
    if (__ensure_recipe_dirs(options)) {
        VLOG_ERROR("oven", "oven_recipe_start: failed to create directories for recipe\n");
        goto error;
    }
    return 0;

error:
    oven_recipe_end();
    return -1;
}

void oven_recipe_end(void)
{
    VLOG_DEBUG("oven", "oven_recipe_end()\n");
    free((void*)g_oven.recipe.name);
    free((void*)g_oven.recipe.toolchain);
    free(g_oven.recipe.target_triple);
    free((void*)g_oven.recipe.source_root);
    free((void*)g_oven.recipe.build_root);
    memset(&g_oven.recipe, 0, sizeof(struct oven_recipe_context));
}

static const char* __get_variable(const char* name, void* context)
{
    // fixed values
    static const char* hostArch = CHEF_ARCHITECTURE_STR;
    static const char* hostPlatform = CHEF_PLATFORM_STR;

    static const struct {
        const char*  name;
        const char** value;
    } variables[] = {
        { "CHEF_TARGET_PLATFORM", &g_oven.variables.target_platform },
        { "CHEF_TARGET_ARCHITECTURE", &g_oven.variables.target_arch },
        { "CHEF_HOST_PLATFORM", &hostPlatform },
        { "CHEF_HOST_ARCHITECTURE", &hostArch },
        { "TOOLCHAIN_PREFIX", &g_oven.recipe.toolchain },
        { "TOOLCHAIN_TARGET_TRIPLE", (const char**)&g_oven.recipe.target_triple },
        { "PROJECT_PATH", &g_oven.paths.project_root },
        { "INSTALL_PREFIX", &g_oven.paths.install_root },
        { "BUILD_INGREDIENTS_PREFIX", &g_oven.paths.build_ingredients_root },
        { NULL, NULL }
    };

    for (int i = 0; variables[i].name != NULL; i++) {
        if (strcmp(variables[i].name, name) == 0) {
            printf("RESOLVED: %s => %s\n", variables[i].name, *(variables[i].value));
            return *(variables[i].value);
        }
    }
    return NULL;
}

char* oven_preprocess_text(const char* original)
{
    return chef_preprocess_text(original, __get_variable, NULL);
}

static struct oven_backend* __get_backend(const char* name)
{
    for (int i = 0; i < sizeof(g_backends) / sizeof(struct oven_backend); i++) {
        if (!strcmp(name, g_backends[i].name)) {
            return &g_backends[i];
        }
    }
    return NULL;
}

static void __cleanup_environment(struct list* keypairs)
{
    struct list_item* item;

    if (keypairs == NULL) {
        return;
    }

    for (item = keypairs->head; item != NULL;) {
        struct list_item*         next    = item->next;
        struct chef_keypair_item* keypair = (struct chef_keypair_item*)item;

        free((void*)keypair->key);
        free((void*)keypair->value);
        free(keypair);

        item = next;
    }
    free(keypairs);
}

static void __cleanup_backend_data(struct oven_backend_data* data)
{
    __cleanup_environment(data->environment);
    free((void*)data->arguments);
    free((void*)data->paths.source);
}

static struct chef_keypair_item* __preprocess_keypair(struct chef_keypair_item* original)
{
    struct chef_keypair_item* keypair;

    keypair = (struct chef_keypair_item*)malloc(sizeof(struct chef_keypair_item));
    if (!keypair) {
        return NULL;
    }

    keypair->key   = platform_strdup(original->key);
    keypair->value = chef_preprocess_text(original->value, __get_variable, NULL);
    if (keypair->key == NULL || keypair->value == NULL) {
        free((void*)keypair->key);
        free((void*)keypair->value);
        free(keypair);
        return NULL;
    }
    return keypair;
}

static struct list* __preprocess_keypair_list(struct list* original)
{
    struct list*      processed;
    struct list_item* item;

    processed = malloc(sizeof(struct list));
    if (!processed) {
        VLOG_ERROR("oven", "failed to allocate memory environment preprocessor\n");
        return NULL;
    }

    list_init(processed);
    if (original == NULL) {
        return processed;
    }
    list_foreach(original, item) {
        struct chef_keypair_item* keypair          = (struct chef_keypair_item*)item;
        struct chef_keypair_item* processedKeypair = __preprocess_keypair(keypair);
        if (!processedKeypair) {
            VLOG_ERROR("oven", "failed to allocate memory environment preprocessor\n");
            __cleanup_environment(processed);
            return NULL;
        }

        list_add(processed, &processedKeypair->list_header);
    }
    return processed;
}

static const char* __append_ingredients_system_path(const char* original, const char* systemRoot)
{
    // '-isystem-after ' (15)
    // '/include' (8)
    // space between (1)
    // zero terminator (1)
    size_t length = strlen(original) + strlen(systemRoot) + 26;
    char*  buffer = calloc(length, 1);
    if (buffer == NULL) {
        return NULL;
    }

    snprintf(buffer, length - 1, "%s -isystem-after %s/include", original, systemRoot);
    return buffer;
}

static struct chef_keypair_item* __compose_keypair(const char* key, const char* value)
{
    struct chef_keypair_item* item = calloc(sizeof(struct chef_keypair_item), 1);
    if (item == NULL) {
        return NULL;
    }
    item->key = platform_strdup(key);
    if (item->key == NULL) {
        free(item);
        return NULL;
    }
    item->value = platform_strdup(value);
    if (item->value == NULL) {
        free((void*)item->key);
        free(item);
        return NULL;
    }
    return item;
}

// Package metadata paths must remain contained within the unpacked toolchain.
static int __is_relative_toolchain_path(const char* path)
{
    const char* component = path;
    const char* separator;

    if (path == NULL || path[0] == '\0') {
        return 0;
    }
    if (path[0] == '/' || path[0] == '\\' ||
        (isalpha((unsigned char)path[0]) && path[1] == ':')) {
        return 0;
    }

    do {
        separator = strpbrk(component, "/\\");
        if ((separator == component && component[0] == '.') ||
            (separator != NULL && separator - component == 1 && component[0] == '.') ||
            (separator == NULL && strcmp(component, ".") == 0) ||
            (separator != NULL && separator - component == 2 && component[0] == '.' && component[1] == '.') ||
            (separator == NULL && strcmp(component, "..") == 0)) {
            return 0;
        }
        component = separator != NULL ? separator + 1 : NULL;
    } while (component != NULL && component[0] != '\0');
    return 1;
}

static int __add_toolchain_keypair(struct list* environment, const char* key, const char* relative)
{
    struct chef_keypair_item* pair;
    char*                     value;

    if (relative == NULL) {
        return 0;
    }
    if (!__is_relative_toolchain_path(relative)) {
        errno = EINVAL;
        return -1;
    }

    value = strpathcombine(g_oven.recipe.toolchain, relative);
    if (value == NULL) {
        return -1;
    }
    pair = __compose_keypair(key, value);
    free(value);
    if (pair == NULL) {
        return -1;
    }
    list_add(environment, &pair->list_header);
    return 0;
}

static int __add_toolchain_compiler_args(
    struct list*                                      environment,
    const struct chef_package_manifest_toolchain_target* target)
{
    char** values;
    char* flattened;
    size_t length;

    if (target == NULL || target->compiler_args.count == 0) {
        return 0;
    }

    values = calloc(target->compiler_args.count + 1, sizeof(char*));
    if (values == NULL) {
        return -1;
    }
    for (size_t i = 0; i < target->compiler_args.count; i++) {
        values[i] = chef_preprocess_text(target->compiler_args.values[i], __get_variable, NULL);
        if (values[i] == NULL) {
            while (i > 0) {
                free(values[--i]);
            }
            free(values);
            return -1;
        }
    }

    flattened = strflatten((const char* const*)values, " ", &length);
    for (size_t i = 0; i < target->compiler_args.count; i++) {
        free(values[i]);
    }
    free(values);
    if (flattened == NULL) {
        return -1;
    }

    for (const char* key = "TOOLCHAIN_COMPILER_ARGS"; key != NULL;) {
        struct chef_keypair_item* pair = __compose_keypair(key, flattened);
        if (pair == NULL) {
            free(flattened);
            return -1;
        }
        list_add(environment, &pair->list_header);
        key = strcmp(key, "TOOLCHAIN_COMPILER_ARGS") == 0 ? "CFLAGS" :
            (strcmp(key, "CFLAGS") == 0 ? "CXXFLAGS" : NULL);
    }
    free(flattened);
    return 0;
}

static int __add_toolchain_environment(struct list* environment)
{
    const struct chef_package_manifest_toolchain_config* toolchain = g_oven.recipe.toolchain_config;
    const struct chef_package_manifest_toolchain_target* target = g_oven.recipe.target;
    struct chef_keypair_item* pair;

    // A package may omit the descriptor for compatibility with older packs.
    if (g_oven.recipe.toolchain == NULL || toolchain == NULL) {
        return 0;
    }

    pair = __compose_keypair("TOOLCHAIN_PREFIX", g_oven.recipe.toolchain);
    if (pair == NULL) {
        return -1;
    }
    list_add(environment, &pair->list_header);

    if (__add_toolchain_keypair(environment, "CC", toolchain->cc) != 0 ||
        __add_toolchain_keypair(environment, "CXX", toolchain->cxx) != 0 ||
        __add_toolchain_keypair(environment, "AR", toolchain->ar) != 0 ||
        __add_toolchain_keypair(environment, "RANLIB", toolchain->ranlib) != 0 ||
        __add_toolchain_keypair(environment, "STRIP", toolchain->strip) != 0 ||
        __add_toolchain_keypair(environment, "LLVM_CONFIG", toolchain->llvm_config) != 0 ||
        __add_toolchain_keypair(environment, "TOOLCHAIN_CMAKE_FILE", toolchain->cmake_file) != 0) {
        return -1;
    }

    if (target != NULL) {
        pair = __compose_keypair("TOOLCHAIN_TARGET", target->name);
        if (pair == NULL) {
            return -1;
        }
        list_add(environment, &pair->list_header);
    }
    if (g_oven.recipe.target_triple != NULL) {
        pair = __compose_keypair("TOOLCHAIN_TARGET_TRIPLE", g_oven.recipe.target_triple);
        if (pair == NULL) {
            return -1;
        }
        list_add(environment, &pair->list_header);
    }
    if (__add_toolchain_compiler_args(environment, target) != 0) {
        return -1;
    }
    return 0;
}

static struct chef_keypair_item* __build_ingredients_system_path_keypair(const char* key, const char* systemRoot)
{
    char tmp[512] = { 0 };
    snprintf(&tmp[0], sizeof(tmp), "-isystem-after %s/include", systemRoot);
    return __compose_keypair(key, &tmp[0]);
}

static int __append_or_update_environ_flags(struct list* environment, const char* systemRoot)
{
    // Look and update/add the following language flags to account for
    // ingredient include paths
    struct list_item* item;
    struct {
        const char* ident;
        int         fixed;
    } idents[] = {
        { "CFLAGS", 0 },
        { "CXXFLAGS", 0 },
        { NULL, 0 }
    };

    // Update any environmental variable already provided by recipe
    list_foreach(environment, item) {
        struct chef_keypair_item* keypair = (struct chef_keypair_item*)item;
        for (int i = 0; idents[i].ident != NULL; i++) {
            if (!strcmp(keypair->key, idents[i].ident)) {
                const char* tmp = keypair->value;
                keypair->value = __append_ingredients_system_path(tmp, systemRoot);
                if (keypair->value == NULL) {
                    keypair->value = tmp;
                    return -1;
                }
                free((void*)tmp);
                idents[i].fixed = 1;
            }
        }
    }

    // Add any that was not provided
    for (int i = 0; idents[i].ident != NULL; i++) {
        if (!idents[i].fixed) {
            item = (struct list_item*)__build_ingredients_system_path_keypair(idents[i].ident, systemRoot);
            if (item == NULL) {
                return -1;
            }
            list_add(environment, item);
        }
    }
    return 0;
}

static int __initialize_backend_data(
    struct oven_backend_data* data,
    const char*               stepSources,
    const char*               profile,
    struct list*              arguments,
    struct list*              environment)
{
    // reset the datastructure
    memset(data, 0, sizeof(struct oven_backend_data));

    // setup expected paths
    data->paths.root              = g_oven.paths.project_root;
    data->paths.install           = g_oven.paths.install_root;
    data->paths.build             = g_oven.recipe.build_root;
    data->paths.build_ingredients = g_oven.paths.build_ingredients_root;
    data->paths.project           = g_oven.recipe.source_root;

    // stepSources is a relative offset into the project root where the source
    // of the current step is. This can sometimes be neccessary when project files are
    // located in sub-directories.
    if (stepSources != NULL) {
        data->paths.source = strpathcombine(g_oven.recipe.source_root, stepSources);
    } else {
        data->paths.source = platform_strdup(g_oven.recipe.source_root);
    }

    data->project_name        = g_oven.recipe.name;
    data->profile_name        = profile != NULL ? profile : "Release";
    data->process_environment = g_oven.process_environment;

    data->platform.host_platform = CHEF_PLATFORM_STR;
    data->platform.host_architecture = CHEF_ARCHITECTURE_STR;
    data->platform.target_platform = g_oven.variables.target_platform;
    data->platform.target_architecture = g_oven.variables.target_arch;
    
    data->environment = __preprocess_keypair_list(environment);
    if (!data->environment) {
        __cleanup_backend_data(data);
        return -1;
    }

    if (g_oven.recipe.toolchain_config != NULL) {
        struct list* toolchainEnvironment = __preprocess_keypair_list(NULL);
        // Toolchain defaults are applied first; explicit step values override them.
        if (toolchainEnvironment == NULL ||
            __add_toolchain_environment(toolchainEnvironment) != 0 ||
            environment_update(toolchainEnvironment, data->environment) != 0) {
            __cleanup_environment(toolchainEnvironment);
            __cleanup_backend_data(data);
            return -1;
        }
        __cleanup_environment(data->environment);
        data->environment = toolchainEnvironment;
    }

    //if (__append_or_update_environ_flags(data->environment)) {
    //    __cleanup_backend_data(data);
    //    return -1;
    //}

    data->arguments = chef_process_argument_list(arguments, __get_variable, NULL);
    if (!data->arguments) {
        __cleanup_backend_data(data);
        return -1;
    }
    return 0;
}

int oven_configure(struct oven_generate_options* options)
{
    struct oven_backend*     backend;
    struct oven_backend_data data;
    int                      status;
    VLOG_DEBUG("oven", "oven_configure(name=%s, system=%s)\n", options->name, options->system);

    if (!options) {
        errno = EINVAL;
        return -1;
    }

    backend = __get_backend(options->system);
    if (backend == NULL || backend->generate == NULL) {
        errno = ENOSYS;
        return -1;
    }

    status = __initialize_backend_data(
        &data,
        options->source_dir,
        options->profile,
        options->arguments,
        options->environment
    );
    if (status) {
        return status;
    }
    
    status = backend->generate(&data, options->system_options);
    __cleanup_backend_data(&data);
    return status;
}

static int __should_generate(const char* system, int skipGeneration)
{
    int combineSupported;

    combineSupported = !strcmp(system, "cmake") ||
            !strcmp(system, "autotools") ||
            !strcmp(system, "autoconf");
    return combineSupported && !skipGeneration;
}

static int __inline_generate(struct oven_build_options* options, struct oven_backend* backend)
{
    struct oven_backend_data data;
    struct list*             generateEnvironment;
    struct list              empty = { 0 };
    int                      status;

    VLOG_TRACE("oven", "configuring step %s (%s)\n", options->name, options->system);
    status = __initialize_backend_data(
        &data,
        options->source_dir,
        options->profile,
        options->generate_arguments != NULL ? options->generate_arguments : &empty,
        options->environment
    );
    if (status) {
        return status;
    }
    generateEnvironment = __preprocess_keypair_list(options->generate_environment);
    if (generateEnvironment == NULL) {
        __cleanup_backend_data(&data);
        return -1;
    }

    status = environment_update(data.environment, generateEnvironment);
    __cleanup_environment(generateEnvironment);
    if (!status) {
        status = backend->generate(&data, options->system_options);
    }
    
    __cleanup_backend_data(&data);
    return status;
}

int oven_build(struct oven_build_options* options)
{
    struct oven_backend*     backend;
    struct oven_backend_data data;
    int                      status;

    if (!options || !options->system) {
        errno = EINVAL;
        return -1;
    }
    VLOG_DEBUG("oven", "oven_build(name=%s, system=%s)\n", options->name, options->system);

    backend = __get_backend(options->system);
    if (backend == NULL || backend->build == NULL) {
        errno = ENOSYS;
        return -1;
    }

    if (__should_generate(options->system, options->skip_generate)) {
        status = __inline_generate(options, backend);
        if (status) {
            VLOG_ERROR("oven", "configuration failed for step %s (%s)\n", options->name, options->system);
            return status;
        }
    }

    VLOG_TRACE("oven", "building and installing step %s (%s)\n", options->name, options->system);
    status = __initialize_backend_data(
        &data,
        options->source_dir,
        options->profile,
        options->arguments,
        options->environment
    );
    if (status) {
        return status;
    }
    status = backend->build(&data, options->system_options);
    __cleanup_backend_data(&data);
    return status;
}

int oven_clean(struct oven_clean_options* options)
{
    struct oven_backend*     backend;
    struct oven_backend_data data;
    int                      status;
    VLOG_DEBUG("oven", "oven_clean(name=%s, system=%s)\n", options->name, options->system);

    if (!options) {
        errno = EINVAL;
        return -1;
    }

    backend = __get_backend(options->system);
    if (backend == NULL || backend->clean == NULL) {
        errno = ENOSYS;
        return -1;
    }

    VLOG_TRACE("oven", "running step %s\n", options->name);
    status = __initialize_backend_data(
        &data,
        options->source_dir,
        options->profile,
        options->arguments,
        options->environment
    );
    if (status) {
        return status;
    }
    
    status = backend->clean(&data, options->system_options);
    __cleanup_backend_data(&data);
    return status;
}
