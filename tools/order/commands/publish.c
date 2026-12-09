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

#include <errno.h>
#include <chef/api/account.h>
#include <chef/api/package.h>
#include <chef/cli.h>
#include <chef/client.h>
#include <chef/package_manifest.h>
#include <chef/platform.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int  account_login_setup(void);

static void __print_help(void)
{
    printf("Usage: order publish <pack-path> [options]\n");
    printf("Waits for the submitted revision. Ctrl-C stops waiting, not server-side publication.\n");
    printf("Options:\n");
    printf("  -p, --publisher\n");
    printf("      The publisher that the package should be published under, defaults only if there is one publisher\n");
    printf("  -c, --channel\n");
    printf("      The channel that should be published to, default is devel\n");
    printf("  -h, --help\n");
    printf("      Print this help message\n");
}

static int __ensure_publisher_valid(const char* requested, char** publisherNameOut)
{
    struct chef_account* account;
    int                  status;

    status = chef_account_get(&account);
    if (status) {
        return status;
    }

    // verify account status is active
    if (chef_account_status(account) != CHEF_ACCOUNT_STATUS_ACTIVE) {
        fprintf(stderr, "account has been suspended, you are not allowed to publish new packages\n");
        status = -EPERM;
        goto cleanup;
    }

    // if publisher is NULL, then we see if there is just one
    if (requested == NULL) {
        struct chef_publisher* publisher;
        if (chef_account_publisher_count(account) > 1)  {
            fprintf(stderr, "order: a publisher was not specified and one could not be inferred\n");
            status = -EINVAL;
            goto cleanup;
        }
        
        publisher = chef_account_publisher(account, 0);
        if (publisher == NULL) {
            fprintf(stderr, "order: no publisher for the package\n");
            status = -EINVAL;
            goto cleanup;
        }
        requested = chef_publisher_name(publisher);
    }

    for (int i = 0; i < chef_account_publisher_count(account); i++) {
        struct chef_publisher* publisher = chef_account_publisher(account, i);
        const char* name = chef_publisher_name(publisher);
        if (name != NULL && requested != NULL && strcmp(requested, name) == 0) {
            if (chef_publisher_verified_status(publisher) != CHEF_ACCOUNT_VERIFIED_STATUS_VERIFIED) {
                fprintf(stderr, "order: publisher name has not been verified yet, please wait for verification status to be approved\n");
                status = -EPERM;
                goto cleanup;
            }
            *publisherNameOut = platform_strdup(name);
            status = *publisherNameOut == NULL ? -ENOMEM : 0;
            goto cleanup;
        }
    }

    fprintf(stderr, "order: publisher name was invalid\n");
    status = -EINVAL;
cleanup:
    chef_account_free(account);
    return status;
}

int publish_main(int argc, char** argv)
{
    struct chef_publish_params    params    = { 0 };
    struct chef_package_manifest* manifest  = NULL;
    char*                         packPath  = NULL;
    char*                         requested = NULL;
    char*                         publisher = NULL;
    int                           retriedLogin = 0;
    int                           status;

    // set default channel
    params.channel = "devel";

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            __print_help();
            return 0;
        } else if (!__parse_string_switch(argv, argc, &i, "-c", 2, "--channel", 9, NULL, (char**)&params.channel)) {
            if (params.channel == NULL || params.channel[0] == '\0') {
                fprintf(stderr, "order: missing channel\n");
                return -1;
            }
            continue;
        } else if (!__parse_string_switch(argv, argc, &i, "-p", 2, "--publisher", 11, NULL, &requested)) {
            if (requested == NULL || requested[0] == '\0') {
                fprintf(stderr, "order: missing publisher\n");
                return -1;
            }
            continue;
        } else if (argv[i][0] == '-') {
            fprintf(stderr, "order: unknown option '%s' for 'publish'\n", argv[i]);
            return -1;
        } else if (argv[i][0] != '-') {
            if (packPath != NULL) {
                printf("only one pack path can be specified\n");
                return -1;
            }

            packPath = argv[i];
        }
    }

    // parse the pack for all the information we need
    if (packPath == NULL) {
        printf("no pack path specified\n");
        return -1;
    }

    status = chef_package_manifest_load(packPath, &manifest);
    if (status != 0) {
        printf("failed to load package: %s\n", strerror(errno));
        return -1;
    }

    // dump information
    printf("publishing package: %s\n", manifest->name);
    printf("platform:           %s\n", manifest->platform);
    printf("architecture:       %s\n", manifest->architecture);
    printf("channel:            %s\n", params.channel);
    printf("version:            %d.%d.%d\n", manifest->version.major, manifest->version.minor, manifest->version.patch);

    // set the parameter values
    params.package = manifest->name;
    params.platform = manifest->platform;
    params.architecture = manifest->architecture;
    params.version = &manifest->version;

    // initialize chefclient
    status = chefclient_initialize();
    if (status != 0) {
        fprintf(stderr, "failed to initialize chefclient\n");
        goto cleanup;
    }
    atexit(chefclient_cleanup);

    // do this in a loop, to catch cases where our login token has
    // expired
    while (1) {
        // ensure we are logged in
        status = account_login_setup();
        if (status != 0) {
            fprintf(stderr, "order: failed to login\n");
            break;
        }

        status = __ensure_publisher_valid(requested, &publisher);
        if (status) {
            if (status == -EACCES && !retriedLogin && getenv("CHEF_API_KEY") == NULL) {
                retriedLogin = 1;
                chefclient_logout();
                continue;
            }
            fprintf(stderr, "order: could not validate the publishing account\n");
            break;
        }
        params.publisher = publisher;

        // publish the package
        status = chefclient_pack_publish(&params, packPath);
        break;
    }

cleanup:
    free(publisher);
    chef_package_manifest_free(manifest);
    return status;
}
