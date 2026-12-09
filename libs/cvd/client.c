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
#include <chef/cvd.h>
#include <chef/containerv/disk/ubuntu.h>
#include <chef/containerv/disk/windows.h>
#include <chef/bits/package.h>
#include <chef/dirs.h>
#include <chef/ingredient.h>
#include <chef/platform.h>
#include <chef/runtime.h>
#include <chef/store.h>
#include <chef/config.h>
#include <gracht/link/socket.h>
#include <gracht/client.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <vlog.h>

#include "chef_cvd_service_client.h"

#if defined(__linux__)
#include <arpa/inet.h>
#include <sys/un.h>

static int __abstract_socket_size(const char* address) {
    return offsetof(struct sockaddr_un, sun_path) + strlen(address);
}

static int __local_size(const char* address) {
    // If the address starts with '@', it is an abstract socket path.
    // Abstract socket paths are not null-terminated, so we need to account for that.
    if (address[0] == '@') {
        return __abstract_socket_size(address);
    }
    return sizeof(struct sockaddr_un);
}

static int __configure_local(struct sockaddr_storage* storage, const char* address)
{
    struct sockaddr_un* local = (struct sockaddr_un*)storage;

    local->sun_family = AF_LOCAL;

    // sanitize the address length
    if (strlen(address) >= sizeof(local->sun_path)) {
        fprintf(stderr, "__configure_local: address too long for local socket: %s\n", address);
        return -1;
    }

    // handle abstract socket paths
    if (address[0] == '@') {
        local->sun_path[0] = '\0';
        strncpy(local->sun_path + 1, address + 1, sizeof(local->sun_path) - 1);
    } else {
        strncpy(local->sun_path, address, sizeof(local->sun_path));
    }
    return 0;
}

static int __configure_local_bind(struct gracht_link_socket* link)
{
    struct sockaddr_storage storage = { 0 };
    struct sockaddr_un*     address = (struct sockaddr_un*)&storage;

    address->sun_family = AF_LOCAL;
    snprintf(&address->sun_path[1],
        sizeof(address->sun_path) - 2,
        "/chef/cvd/clients/%u",
        getpid()
    );

    gracht_link_socket_set_bind_address(link, &storage, __abstract_socket_size(&address->sun_path[1]));
    return 0;
}
#elif defined(_WIN32)
#include <windows.h>
#include <process.h>
#include <ws2ipdef.h>

// Windows 10 Insider build 17063 ++ 
#include <afunix.h>

static int __abstract_socket_size(const char* address) {
    return (int)(offsetof(struct sockaddr_un, sun_path) + strlen(address));
}

static int __local_size(const char* address) {
    return sizeof(struct sockaddr_un);
}

static int __configure_local(struct sockaddr_storage* storage, const char* address)
{
    struct sockaddr_un* local = (struct sockaddr_un*)storage;

    local->sun_family = AF_UNIX;
    strncpy(local->sun_path, address, sizeof(local->sun_path));
    return 0;
}

static int __configure_local_bind(struct gracht_link_socket* link)
{
    struct sockaddr_storage storage = { 0 };
    struct sockaddr_un*     address = (struct sockaddr_un*)&storage;

    address->sun_family = AF_UNIX;
    snprintf(&address->sun_path[1],
        sizeof(address->sun_path) - 2,
        "/chef/cvd/clients/%u",
        _getpid()
    );

    gracht_link_socket_set_bind_address(link, &storage, __abstract_socket_size(&address->sun_path[1]));
    return 0;
}
#endif

static void __configure_inet4(struct sockaddr_storage* storage, struct chef_config_address* config)
{
    struct sockaddr_in* inet4 = (struct sockaddr_in*)storage;

    inet4->sin_family = AF_INET;
    inet4->sin_addr.s_addr = inet_addr(config->address);
    inet4->sin_port = htons(config->port);
}

static int init_link_config(struct gracht_link_socket* link, enum gracht_link_type type, struct chef_config_address* config)
{
    struct sockaddr_storage addr_storage = { 0 };
    socklen_t               size;
    int                     domain = 0;
    int                     status;
    VLOG_DEBUG("bake", "init_link_config(link=%i, type=%s)\n", type, config->type);

    if (!strcmp(config->type, "local")) {
        status = __configure_local_bind(link);
        if (status) {
            VLOG_ERROR("bake", "__init_link_config failed to configure local bind address\n");
            return status;
        }

        status = __configure_local(&addr_storage, config->address);
        if (status) {
            VLOG_ERROR("bake", "init_link_config failed to configure local link\n");
            return status;
        }
        domain = addr_storage.ss_family;
        size = __local_size(config->address);

        VLOG_DEBUG("bake", "connecting to %s\n", config->address);
    } else if (!strcmp(config->type, "inet4")) {
        __configure_inet4(&addr_storage, config);
        domain = AF_INET;
        size = sizeof(struct sockaddr_in);
        
        VLOG_DEBUG("bake", "connecting to %s:%u\n", config->address, config->port);
    } else if (!strcmp(config->type, "inet6")) {
        // TODO
        domain = AF_INET6;
        size = sizeof(struct sockaddr_in6);
    } else {
        VLOG_ERROR("bake", "init_link_config invalid link type %s\n", config->type);
        return -1;
    }

    gracht_link_socket_set_type(link, type);
    gracht_link_socket_set_connect_address(link, (const struct sockaddr_storage*)&addr_storage, size);
    gracht_link_socket_set_domain(link, domain);
    return 0;
}

int bake_client_initialize(struct __bake_build_context* bctx)
{
    struct gracht_link_socket*         link;
    struct gracht_client_configuration clientConfiguration;
    int                                code;
    VLOG_DEBUG("bake", "kitchen_client_initialize()\n");

    code = gracht_link_socket_create(&link);
    if (code) {
        VLOG_ERROR("bake", "kitchen_client_initialize: failed to initialize socket\n");
        return code;
    }

        init_link_config(link,
    #if defined(_WIN32)
        gracht_link_stream_based,
    #else
        gracht_link_packet_based,
    #endif
        &bctx->cvd_address);

    gracht_client_configuration_init(&clientConfiguration);
    gracht_client_configuration_set_link(&clientConfiguration, (struct gracht_link*)link);

    code = gracht_client_create(&clientConfiguration, &bctx->cvd_client);
    if (code) {
        VLOG_ERROR("bake", "kitchen_client_initialize: error initializing client library %i, %i\n", errno, code);
        return code;
    }

    code = gracht_client_connect(bctx->cvd_client);
    if (code) {
        int error = errno;
        VLOG_ERROR("bake", "kitchen_client_initialize: failed to connect client %i, %i\n", errno, code);
        gracht_client_shutdown(bctx->cvd_client);
        bctx->cvd_client = NULL;
        errno = error;
        return code;
    }

    return code;
}


static enum chef_status __chef_status_from_errno(void) {
    switch (errno) {

        default:
            return CHEF_STATUS_INTERNAL_ERROR;
    }
}

static int __is_windows_build_base(const char* base)
{
    if (base != NULL && strncmp(base, "windows", 7) == 0) {
        return 1;
    }
    return 0;
}

static int __path_is_directory(const char* path)
{
    struct platform_stat st;
    if (path == NULL) {
        return 0;
    }

    return (platform_stat(path, &st) == 0 && st.type == PLATFORM_FILETYPE_DIRECTORY) ? 1 : 0;
}

static int __path_exists(const char* path)
{
    struct platform_stat st;

    if (path == NULL || path[0] == '\0') {
        return 0;
    }

    return platform_stat(path, &st) == 0 ? 1 : 0;
}

static char* __path_join_if_exists(const char* base, const char* name)
{
    char* candidate;

    if (base == NULL || name == NULL) {
        return NULL;
    }

    candidate = strpathcombine(base, name);
    if (candidate == NULL) {
        return NULL;
    }

    if (!__path_exists(candidate)) {
        free(candidate);
        return NULL;
    }
    return candidate;
}

// Windows base images are constructed by mkwbase, and we expect them to have the following structure:
// - windowsfilter/
// - windowsfilter/layerchain.json
// - base.json
// - UtilityVM/ (optional, only for wcow images)
static int __resolve_windows_rootfs_layout(const char* imageDirectory, char** rootfsOut, char** utilityVMOut)
{
    char* windowsFilterDirectory;
    char* layerchainPath;

    if (!__path_is_directory(imageDirectory)) {
        VLOG_ERROR("cvd", "windows image path is not a directory: %s\n", imageDirectory);
        return -1;
    }

    // TODO: we could parse base.json to get exact structure and format
    // instead of relying on convention.

    windowsFilterDirectory = __path_join_if_exists(imageDirectory, "windowsfilter");
    if (windowsFilterDirectory != NULL && __path_is_directory(windowsFilterDirectory)) {
        *rootfsOut = windowsFilterDirectory;
        *utilityVMOut = __path_join_if_exists(imageDirectory, "UtilityVM");
        return 0;
    }

    layerchainPath = __path_join_if_exists(imageDirectory, "layerchain.json");
    if (layerchainPath != NULL) {
        free(layerchainPath);
        *rootfsOut = platform_strdup(imageDirectory);
        return *rootfsOut == NULL ? -1 : 0;
    }
    return -1;
}

static int __resolve_windows_lcow_uvm(char* lcowUvmDirectory, struct chef_create_parameters* params)
{
    char* kernel = NULL;
    char* initrd = NULL;
    char* boot   = NULL;

    if (containerv_disk_lcow_detect_uvm_files(lcowUvmDirectory, &kernel, &initrd, &boot) != 0) {
        fprintf(stderr, "cvctl: invalid LCOW UVM bundle at %s\n", lcowUvmDirectory);
        return -1;
    }

    params->guest_windows.lcow_kernel_file     = kernel;
    params->guest_windows.lcow_initrd_file     = initrd;
    params->guest_windows.lcow_boot_parameters = boot;
    params->guest_windows.lcow_uvm_image_path  = lcowUvmDirectory;
    return 0;
}

static void __initialize_layers(
    struct chef_create_parameters* params,
    const char*                    rootfs,
    struct __bake_build_context*   bctx,
    enum chef_guest_type           guestType)
{
    struct chef_layer_descriptor* layer;
    const char*                   projectTarget;
    const char*                   storeTarget;
    const uint32_t                layerCount = guestType == CHEF_GUEST_TYPE_WINDOWS ? 3U : 4U;
    VLOG_DEBUG("cvd", "__initialize_layers(rootfs=%s, guest=%s)\n", rootfs, guestType == CHEF_GUEST_TYPE_WINDOWS ? "windows" : "linux");

    chef_create_parameters_layers_add(params, layerCount);

    projectTarget = guestType == CHEF_GUEST_TYPE_WINDOWS ? "C:\\chef\\project" : "/chef/project";
    storeTarget = guestType == CHEF_GUEST_TYPE_WINDOWS ? "C:\\chef\\store" : "/chef/store";

    // setup the base rootfs
    layer = chef_create_parameters_layers_get(params, 0);
    layer->type = CHEF_LAYER_TYPE_BASE_ROOTFS;
    layer->source = platform_strdup(rootfs);
    layer->target = platform_strdup("/");
    layer->options = 0;

    // setup the project mount
    layer = chef_create_parameters_layers_get(params, 1);
    layer->type = CHEF_LAYER_TYPE_HOST_DIRECTORY;
    layer->source = platform_strdup(bctx->host_cwd);
    layer->target = platform_strdup(projectTarget);
    layer->options = CHEF_MOUNT_OPTIONS_READONLY;

    // setup the store mount
    layer = chef_create_parameters_layers_get(params, 2);
    layer->type = CHEF_LAYER_TYPE_HOST_DIRECTORY;
    layer->source = platform_strdup(chef_dirs_store());
    layer->target = platform_strdup(storeTarget);
    layer->options = CHEF_MOUNT_OPTIONS_READONLY;

    if (guestType == CHEF_GUEST_TYPE_LINUX) {
        // initialize the overlay layer, this is an writable layer
        // to capture all the changes
        layer = chef_create_parameters_layers_get(params, 3);
        layer->type = CHEF_LAYER_TYPE_OVERLAY;
    }
}

// Initialize the base rootfs for the build container if, and only if, it's not already
// initialized. We use the build cache, and check key "rootfs-initialized" to see if we've
// already done this.
static char* __initialize_maybe_rootfs(
    struct recipe*                 recipe,
    const char*                    platform,
    const char*                    architecture,
    struct build_cache*            cache,
    struct chef_create_parameters* params,
    const char*                    lcowUvmUrl)
{
    const char* base;
    char*       rootfs;
    int         status;
    VLOG_DEBUG("bake", "__initialize_maybe_rootfs(uuid=%s)\n", build_cache_uuid(cache));

    base = recipe_build_base(recipe, CHEF_PLATFORM_STR, platform);
    if (base == NULL) {
        VLOG_ERROR("cvd", "failed to determine base rootfs for platform %s\n", platform);
        return NULL;
    }

    rootfs = chef_dirs_rootfs_new(build_cache_uuid(cache));
    if (rootfs == NULL) {
        VLOG_ERROR("bake", "__initialize_maybe_rootfs: failed to allocate memory for rootfs\n");
        return NULL;
    }

    if (params->gtype == CHEF_GUEST_TYPE_WINDOWS) {
        char* unpackedRootFS = NULL;
        char* utilityVMPath = NULL;

        status = containerv_disk_setup_wcow_uvm(rootfs, base);
        if (status) {
            VLOG_ERROR("cvd", "failed to resolve the windows image\n");
            free(rootfs);
            return NULL;
        }
        
        status = __resolve_windows_rootfs_layout(rootfs, &unpackedRootFS, &utilityVMPath);
        if (status) {
            VLOG_ERROR("cvd", "failed to resolve the windows image structure\n");
            free(rootfs);
            return NULL;
        }

        params->guest_windows.wcow_utilityvm_path = platform_strdup(utilityVMPath);
        
        free(rootfs);
        return unpackedRootFS;
    } else {
        // On windows, linux containers require special UVM setup in addition
        // to the rootfs overlay. The UVM setup is done here.
#ifdef CHEF_ON_WINDOWS
        char* lcowUvmDirectory = NULL;
        struct containerv_disk_lcow_uvm_config lcowUvmConfig = {
            .uvm_url = lcowUvmUrl
        };

        status = containerv_disk_setup_lcow_uvm(
            lcowUvmUrl != NULL && lcowUvmUrl[0] != '\0' ? &lcowUvmConfig : NULL,
            &lcowUvmDirectory);
        if (status) {
            fprintf(stderr, "cvctl: failed to fetch LCOW UVM bundle\n");
            free(rootfs);
            return NULL;
        }
        
        status = __resolve_windows_lcow_uvm(lcowUvmDirectory, params);
        if (status) {
            fprintf(stderr, "cvctl: failed to resolve LCOW UVM configuration from %s\n", lcowUvmDirectory);
            free(lcowUvmDirectory);
            free(rootfs);
            return NULL;
        }
#endif
        // Runtime settings belong to each create request, even when the rootfs
        // was already unpacked by an earlier build.
        if (build_cache_key_bool(cache, "rootfs-initialized")) {
            VLOG_DEBUG("bake", "__initialize_maybe_rootfs: reusing initialized rootfs\n");
            return rootfs;
        }
        status = containerv_disk_setup_ubuntu_rootfs(rootfs, base);
        if (status) {
            VLOG_ERROR("cvd", "failed to resolve the ubuntu rootfs image\n");
            free(rootfs);
            return NULL;
        }
    }

    build_cache_transaction_begin(cache);
    build_cache_key_set_bool(cache, "rootfs-initialized", 1);
    build_cache_transaction_commit(cache);
    return rootfs;
}

enum chef_status bake_client_create_container(struct __bake_build_context* bctx)
{
    struct gracht_message_context context;
    struct chef_create_parameters params;
    const char*                   base;
    int                           status;
    enum chef_status              chstatus;
    char*                         rootfs = NULL;
    char*                         utilityVMPath = NULL;
    char                          cvdid[64];
    VLOG_DEBUG("bake", "bake_client_create_container()\n");
    
    chef_create_parameters_init(&params);

    base = recipe_build_base(bctx->recipe, CHEF_PLATFORM_STR, bctx->target_platform);
    if (base == NULL) {
        VLOG_ERROR("cvd", "bake_client_create_container: no build base for host %s and target %s\n",
            CHEF_PLATFORM_STR, bctx->target_platform);
        chef_create_parameters_destroy(&params);
        return CHEF_STATUS_FAILED_ROOTFS_SETUP;
    }
    
    params.id = platform_strdup(build_cache_uuid(bctx->build_cache));
    params.gtype = __is_windows_build_base(base) ? CHEF_GUEST_TYPE_WINDOWS : CHEF_GUEST_TYPE_LINUX;
    bctx->guest_type = params.gtype;
    VLOG_DEBUG("bake", "bake_client_create_container: target_platform=%s base=%s guest=%s\n",
        bctx->target_platform,
        base != NULL ? base : "(null)",
        params.gtype == CHEF_GUEST_TYPE_WINDOWS ? "windows" : "linux");

    chef_policy_spec_init(&params.policy);
    chef_policy_spec_plugins_add(&params.policy, 2);

    // Setup build container policy plugins
    chef_policy_spec_plugins_get(&params.policy, 0)->name = platform_strdup("file-control");
    chef_policy_spec_plugins_get(&params.policy, 1)->name = platform_strdup("package-management");
        
    rootfs = __initialize_maybe_rootfs(
        bctx->recipe,
        bctx->target_platform,
        bctx->target_architecture,
        bctx->build_cache,
        &params,
        bctx->lcow_uvm_url
    );
    if (rootfs == NULL) {
        chef_create_parameters_destroy(&params);
        VLOG_ERROR("bake", "bake_client_create_container: failed to resolve build rootfs\n");
        return CHEF_STATUS_FAILED_ROOTFS_SETUP;
    }

    if (params.gtype == CHEF_GUEST_TYPE_WINDOWS && utilityVMPath != NULL) {
        params.guest_windows.wcow_utilityvm_path = platform_strdup(utilityVMPath);
    }

    __initialize_layers(&params, rootfs, bctx, params.gtype);
    VLOG_DEBUG("bake", "bake_client_create_container: initialized %u layers\n", params.layers_count);

    if (params.guest_windows.wcow_parent_layers == NULL) {
        params.guest_windows.wcow_parent_layers = calloc(1, 1);
        if (params.guest_windows.wcow_parent_layers == NULL) {
            chef_create_parameters_destroy(&params);
            free(rootfs);
            free(utilityVMPath);
            return CHEF_STATUS_INTERNAL_ERROR;
        }
    }

    VLOG_DEBUG("bake", "bake_client_create_container: sending create request\n");
    
    status = chef_cvd_create(bctx->cvd_client, &context, &params);
    VLOG_DEBUG("bake", "bake_client_create_container: create request status=%i\n", status);
    
    chef_create_parameters_destroy(&params);
    free(rootfs);
    free(utilityVMPath);
    if (status) {
        VLOG_ERROR("bake", "bake_client_create_container failed to create client\n");
        return status;
    }

    VLOG_DEBUG("bake", "bake_client_create_container: waiting for create response\n");
    gracht_client_wait_message(bctx->cvd_client, &context, GRACHT_MESSAGE_BLOCK);
    VLOG_DEBUG("bake", "bake_client_create_container: received create response\n");
    chef_cvd_create_result(bctx->cvd_client, &context, &cvdid[0], sizeof(cvdid) - 1, &chstatus);
    VLOG_DEBUG("bake", "bake_client_create_container: create response status=%i id=%s\n", chstatus, &cvdid[0]);
    if (chstatus == CHEF_STATUS_SUCCESS) {
        bctx->cvd_id = platform_strdup(&cvdid[0]);
        if (bctx->cvd_id == NULL) {
            VLOG_FATAL("bake", "failed to allocate memory for CVD id\n");
        }
    }
    return chstatus;
}

enum chef_status bake_client_spawn(
    struct __bake_build_context* bctx,
    const char*                  command,
    enum chef_spawn_options      options,
    unsigned int*                pidOut)
{
    struct gracht_message_context context;
    int                           status;
    enum chef_status              chstatus;
    uint8_t*                      flatenv = NULL;
    size_t                        flatenvLength = 0;
    VLOG_DEBUG("bake", "bake_client_spawn(cmd=%s)\n", command);

    if (bctx->base_environment != NULL) {
        flatenv = environment_flatten(bctx->base_environment, &flatenvLength);
        if (flatenv == NULL) {
            return CHEF_STATUS_INTERNAL_ERROR;
        }
    }

    status = chef_cvd_spawn(
        bctx->cvd_client,
        &context,
        &(struct chef_spawn_parameters) {
            .container_id = bctx->cvd_id,
            .command = (char*)command,
            .options = options,
            .environment = flatenv,
            .environment_count = (uint32_t)flatenvLength
            /* .user = */
        }
    );
    if (status != 0) {
        VLOG_ERROR("bake", "bake_client_spawn: failed to execute %s\n", command);
        return status;
    }
    gracht_client_wait_message(bctx->cvd_client, &context, GRACHT_MESSAGE_BLOCK);
    chef_cvd_spawn_result(bctx->cvd_client, &context, pidOut, &chstatus);
    return chstatus;
}

enum chef_status bake_client_upload(struct __bake_build_context* bctx, const char* hostPath, const char* containerPath)
{
    struct gracht_message_context context;
    int                           status;
    enum chef_status              chstatus;
    VLOG_DEBUG("bake", "bake_client_upload(host=%s, child=%s)\n", hostPath, containerPath);

    status = chef_cvd_upload(
        bctx->cvd_client,
        &context,
        &(struct chef_file_parameters) {
            .container_id = bctx->cvd_id,
            .source_path = (char*)hostPath,
            .destination_path = (char*)containerPath,
            .user.username = ""
        }
    );
    if (status != 0) {
        VLOG_ERROR("bake", "bake_client_upload: failed to upload %s\n", hostPath);
        return status;
    }
    gracht_client_wait_message(bctx->cvd_client, &context, GRACHT_MESSAGE_BLOCK);
    chef_cvd_upload_result(bctx->cvd_client, &context, &chstatus);
    return chstatus;
}

enum chef_status bake_client_download(struct __bake_build_context* bctx, const char* containerPath, const char* hostPath)
{
    struct gracht_message_context context;
    enum chef_status result = CHEF_STATUS_INTERNAL_ERROR;
    int status = chef_cvd_download(bctx->cvd_client, &context,
        &(struct chef_file_parameters) {
            .container_id = bctx->cvd_id,
            .source_path = (char*)containerPath,
            .destination_path = (char*)hostPath,
            .user.username = ""
        });
    if (status != 0) return status;
    if (gracht_client_wait_message(bctx->cvd_client, &context, GRACHT_MESSAGE_BLOCK) != 0) {
        return CHEF_STATUS_INTERNAL_ERROR;
    }
    if (chef_cvd_download_result(bctx->cvd_client, &context, &result) != 0) {
        return CHEF_STATUS_INTERNAL_ERROR;
    }
    return result;
}

enum chef_status bake_client_destroy_container(struct __bake_build_context* bctx)
{
    struct gracht_message_context context;
    int                           status;
    enum chef_status              chstatus;
    VLOG_DEBUG("bake", "bake_client_destroy_container()\n");

    if (bctx->cvd_id == NULL) {
        VLOG_DEBUG("bake", "bake_client_destroy_container: no container to destroy\n");
        return CHEF_STATUS_SUCCESS;
    }

    status = chef_cvd_destroy(bctx->cvd_client, &context, bctx->cvd_id);
    if (status != 0) {
        VLOG_ERROR("bake", "bake_client_destroy_container: failed to invoke destroy\n");
        return status;
    }
    gracht_client_wait_message(bctx->cvd_client, &context, GRACHT_MESSAGE_BLOCK);
    chef_cvd_destroy_result(bctx->cvd_client, &context, &chstatus);

    // make sure we do not retry destruction
    if (chstatus == CHEF_STATUS_SUCCESS) {
        free(bctx->cvd_id);
        bctx->cvd_id = NULL;
    }
    return chstatus;
}
