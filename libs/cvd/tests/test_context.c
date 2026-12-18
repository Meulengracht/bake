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
 */

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <chef/cvd.h>
#include <errno.h>
#include <stdio.h>

static int g_initializeCalls;
static int g_destroyCalls;
static int g_connectError;

const char* build_cache_uuid(struct build_cache* cache)
{
    (void)cache;
    return "context-test";
}

int bake_client_initialize(struct __bake_build_context* context)
{
    assert(context != NULL);
    g_initializeCalls++;
    errno = g_connectError;
    return g_connectError != 0 ? -1 : 0;
}

enum chef_status bake_client_destroy_container(struct __bake_build_context* context)
{
    assert(context != NULL);
    assert(context->cvd_id == NULL);
    g_destroyCalls++;
    errno = EAGAIN;
    return CHEF_STATUS_SUCCESS;
}

int main(void)
{
    struct chef_config_address address = {.type = "local", .address = "@/chef/test-missing"};
    struct __bake_build_options options = {
        .cwd = ".",
        .recipe_path = "recipe.yaml",
        .target_platform = "vali",
        .target_architecture = "amd64",
        .cvd_address = &address
    };
    struct __bake_build_context* context;

    g_connectError = ECONNREFUSED;
    context = build_context_create(&options);
    assert(context == NULL);
    assert(errno == ECONNREFUSED);
    assert(g_initializeCalls == 1);
    assert(g_destroyCalls == 1);

    g_connectError = 0;
    context = build_context_create(&options);
    assert(context != NULL);
    assert(g_initializeCalls == 2);
    build_context_destroy(context);

    options.cvd_address = NULL;
    context = build_context_create(&options);
    assert(context != NULL);
    assert(g_initializeCalls == 2);
    build_context_destroy(context);
    build_context_destroy(NULL);
    assert(g_destroyCalls == 3);
    puts("PASS: refused CVD connection returns NULL, preserves errno and cleans up");
    return 0;
}
