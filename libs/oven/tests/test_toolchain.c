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
#include <chef/store.h>
#include <chef/toolchain.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

static const char* g_expectedHost;
static const char* g_expectedPackage;
static int g_storeCalls;
static struct chef_package_manifest_toolchain_target g_targets[] = {
    {.name = "linux"},
    {.name = "vali", .triple = "$[[ CHEF_TARGET_ARCHITECTURE ]]-uml-vali"},
    {.name = "windows"}
};
static struct chef_package_manifest g_manifest = {
    .type = CHEF_PACKAGE_TYPE_TOOLCHAIN,
    .toolchain = {
        .targets = g_targets,
        .targets_count = sizeof(g_targets) / sizeof(g_targets[0])
    }
};

int store_package_path(struct store_package* package, const char** pathOut)
{
    assert(strcmp(package->platform, g_expectedHost) == 0);
    assert(strcmp(package->arch, "amd64") == 0);
    assert(strcmp(package->name, g_expectedPackage) == 0);
    assert(strcmp(package->channel, "devel") == 0);
    g_storeCalls++;
    *pathOut = "toolchain.pack";
    return 0;
}

int chef_package_manifest_load(const char* path, struct chef_package_manifest** manifestOut)
{
    assert(strcmp(path, "toolchain.pack") == 0);
    *manifestOut = &g_manifest;
    return 0;
}

void chef_package_manifest_free(struct chef_package_manifest* manifest)
{
    assert(manifest == &g_manifest || manifest == NULL);
}

int main(void)
{
    const char* yaml =
        "name: cross\nversion: 1.0.0\nauthor: Test\nemail: test@test.com\n"
        "platforms:\n"
        "- name: windows\n  target: vali\n  toolchain: test/windows-cc=devel\n"
        "- name: linux\n  target: vali\n  toolchain: test/linux-cc=devel\n"
        "- name: linux\n  target: missing\n  toolchain: test/linux-cc=devel\n"
        "- name: linux\n  toolchain: test/linux-cc=devel\n"
        "- name: windows\n  toolchain: test/windows-cc=devel\n";
    const char* hosts[] = {"linux", "windows"};
    const char* packages[] = {"test/linux-cc", "test/windows-cc"};
    struct recipe* recipe = NULL;
    struct chef_toolchain toolchain = {0};
    int status;

    assert(recipe_parse((void*)yaml, strlen(yaml), &recipe) == 0);
    for (size_t i = 0; i < 2; i++) {
        g_expectedHost = hosts[i];
        g_expectedPackage = packages[i];
        g_storeCalls = 0;
        status = chef_toolchain_resolve(recipe, "platform", "vali", hosts[i],
            "amd64", "/toolchains", &toolchain);
        assert(status == 0);
        assert(g_storeCalls == 1);
        assert(strcmp(toolchain.package_name, packages[i]) == 0);
        assert(toolchain.target == &g_targets[1]);
        chef_toolchain_destroy(&toolchain);

        status = chef_toolchain_resolve(recipe, "platform", hosts[i], hosts[i],
            "amd64", "/toolchains", &toolchain);
        assert(status == 0);
        assert(strcmp(toolchain.target->name, hosts[i]) == 0);
        chef_toolchain_destroy(&toolchain);
    }

    g_expectedPackage = "test/part-cc";
    status = chef_toolchain_resolve(recipe, "test/part-cc=devel", "vali", "windows",
        "amd64", "/toolchains", &toolchain);
    assert(status == 0);
    assert(strcmp(toolchain.package_name, "test/part-cc") == 0);
    assert(toolchain.target == &g_targets[1]);
    chef_toolchain_destroy(&toolchain);

    g_storeCalls = 0;
    status = chef_toolchain_resolve(recipe, "platform", "vali", "macos",
        "amd64", "/toolchains", &toolchain);
    assert(status != 0 && errno == ENOENT);
    assert(g_storeCalls == 0);

    g_expectedHost = "linux";
    g_expectedPackage = packages[0];
    status = chef_toolchain_resolve(recipe, "platform", "missing", "linux",
        "amd64", "/toolchains", &toolchain);
    assert(status != 0 && errno == ENOENT);
    assert(g_storeCalls == 1);
    assert(toolchain.manifest == NULL);
    recipe_destroy(recipe);
    puts("PASS: host toolchain packages, Vali profiles and missing host/profile rejection");
    return 0;
}
