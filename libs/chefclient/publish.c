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
#include <chef/client.h>
#include <chef/platform.h>
#include <chef/api/package.h>
#include <curl/curl.h>
#include <curl/mprintf.h>
#include <jansson.h>
#include <limits.h>
#include "private.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vlog.h>

extern const char* chefclient_api_base_url(void);

#define PUBLISH_REQUEST_TIMEOUT  15L
#define PUBLISH_MAX_FAILURES     4
#define PUBLISH_MAX_RETRY_DELAY  60

static int __file_seek_offset(FILE* file, curl_off_t offset, int origin)
{
#if defined(_WIN32)
    return _fseeki64(file, offset, origin);
#else
    return fseeko(file, (off_t)offset, origin);
#endif
}

static int __get_file_size(FILE* file, curl_off_t* sizeOut)
{
    int status = __file_seek_offset(file, 0, SEEK_END);
    if (status != 0) {
        return -1;
    }

#if defined(_WIN32)
    *sizeOut = _ftelli64(file);
#else
    *sizeOut = ftello(file);
#endif
    if (*sizeOut < 0) {
        return -1;
    }
    return __file_seek_offset(file, 0, SEEK_SET);
}

struct __initiate_response {
    const char* upload_token;
    int         revision;
};

static json_t* __create_publish_request(struct chef_publish_params* params, const char* path)
{
    FILE*      file;
    curl_off_t fileSize;
    int        status;
    json_t*    request;

    file = fopen(path, "rb");
    if (file == NULL) {
        VLOG_ERROR("chef-client", "__create_publish_request: failed to open package %s\n", path);
        return NULL;
    }
    status = __get_file_size(file, &fileSize);
    fclose(file);
    if (status != 0) {
        VLOG_ERROR("chef-client", "__create_publish_request: failed to determine package size\n");
        return NULL;
    }

    request = json_object();
    if (!request) {
        return NULL;
    }

    json_object_set_new(request, "PublisherName", json_string(params->publisher));
    json_object_set_new(request, "PackageName", json_string(params->package));
    json_object_set_new(request, "Platform", json_string(params->platform));
    json_object_set_new(request, "Architecture", json_string(params->architecture));
    json_object_set_new(request, "Size", json_integer((json_int_t)fileSize));
    json_object_set_new(request, "Major", json_integer(params->version->major));
    json_object_set_new(request, "Minor", json_integer(params->version->minor));
    json_object_set_new(request, "Patch", json_integer(params->version->patch));
    if (params->version->tag != NULL) {
        json_object_set_new(request, "Tag", json_string(params->version->tag));
    }
    return request;
}

static int __parse_initiate_response(struct chef_request* request, struct __initiate_response* context)
{
    json_t*     root = json_loadb(request->response, request->response_index, JSON_REJECT_DUPLICATES, NULL);
    const char* token;
    json_int_t  revision;

    if (json_unpack(root, "{s:s,s:I}", "upload-token", &token, "revision", &revision) != 0 ||
        token[0] == '\0' || revision < 1 || revision > INT_MAX) {
        json_decref(root);
        return -EINVAL;
    }
    context->upload_token = platform_strdup(token);
    context->revision = (int)revision;
    json_decref(root);
    return context->upload_token != NULL ? 0 : -ENOMEM;
}

static int __get_publish_initate_url(char* urlBuffer, size_t bufferSize)
{
    int written = snprintf(urlBuffer, bufferSize - 1, 
        "%s/package/publish/initiate",
        chefclient_api_base_url()
    );
    return written < (bufferSize - 1) ? 0 : -1;
}

static int __get_publish_upload_url(CURL* curl, const char* key, char* urlBuffer, size_t bufferSize)
{
    char* escapedKey;
    int written = snprintf(urlBuffer, bufferSize - 1, 
        "%s/package/publish/upload?key=",
        chefclient_api_base_url()
    );
    if (written >= (bufferSize - 1)) {
        return -1;
    }

    escapedKey = curl_easy_escape(curl, key, 0);
    if (escapedKey == NULL) {
        return -1;
    }

    written += snprintf(urlBuffer + written, bufferSize - (size_t)written - 1, "%s", escapedKey);
    curl_free(escapedKey);
    return written < (bufferSize - 1) ? 0 : -1;
}

static int __publish_request(json_t* json, struct __initiate_response* context)
{
    struct chef_request* request;
    CURLcode             code;
    char*                body   = NULL;
    int                  status = -EIO;
    char                 buffer[512];
    long                 httpCode;

    request = chef_request_new(CHEF_CLIENT_API_SECURE, 1);
    if (!request) {
        VLOG_ERROR("chef-client", "__publish_request: failed to create request\n");
        return -1;
    }

    if (__get_publish_initate_url(buffer, sizeof(buffer)) != 0) {
        VLOG_ERROR("chef-client", "__publish_request: buffer too small for publish link\n");
        goto cleanup;
    }

    code = curl_easy_setopt(request->curl, CURLOPT_URL, &buffer[0]);
    if (code != CURLE_OK || curl_easy_setopt(request->curl, CURLOPT_TIMEOUT, PUBLISH_REQUEST_TIMEOUT) != CURLE_OK) {
        VLOG_ERROR("chef-client", "__publish_request: failed to configure publish request\n");
        goto cleanup;
    }

    body = json_dumps(json, 0);
    if (body == NULL) {
        status = -ENOMEM;
        goto cleanup;
    }
    code = curl_easy_setopt(request->curl, CURLOPT_POSTFIELDS, body);
    if (code != CURLE_OK) {
        VLOG_ERROR("chef-client", "__publish_request: failed to set body [%s]\n", request->error);
        goto cleanup;
    }

    code = chef_request_set_content_type(request, "application/json");
    if (code != CURLE_OK) {
        VLOG_ERROR("chef-client", "__publish_request: failed to set content type [%s]\n", request->error);
        goto cleanup;
    }

    code = chef_request_execute(request);
    if (code != CURLE_OK) {
        goto cleanup;
    }

    if (curl_easy_getinfo(request->curl, CURLINFO_RESPONSE_CODE, &httpCode) != CURLE_OK) {
        goto cleanup;
    }
    if (httpCode != 200) {
        status = httpCode == 401 ? -EACCES : -EIO;
        errno = -status;
        VLOG_ERROR("chef-client", "publish initiation returned HTTP %ld\n", httpCode);
        goto cleanup;
    }

    status = __parse_initiate_response(request, context);

cleanup:
    free(body);
    chef_request_delete(request);
    return status;
}

struct file_upload_context {
    FILE*      file;
    curl_off_t length;
    curl_off_t uploaded;
};

static int __file_upload_context_init(struct file_upload_context* context, const char* path)
{
    int status;

    context->file = fopen(path, "rb");
    if (context->file == NULL) {
        return -1;
    }

    status = __get_file_size(context->file, &context->length);
    if (status != 0) {
        VLOG_ERROR("chef-client", "__file_upload_context_init: failed to determine package size\n");
        fclose(context->file);
        context->file = NULL;
        return -1;
    }

    context->uploaded = 0;
    return 0;
}

static void __update_progress(struct file_upload_context* context)
{
    int percent = context->length == 0
        ? 100
        : (int)((context->uploaded * 100) / context->length);
    
    // print a fancy progress bar with percentage, upload progress and a moving
    // bar being filled
    printf("\33[2K\r[");
    for (int i = 0; i < 20; i++) {
        if (i < percent / 5) {
            printf("#");
        }
        else {
            printf(" ");
        }
    }
    printf("| %3d%%] %6lld / %6lld bytes", percent, (long long)context->uploaded, (long long)context->length);
    if (context->uploaded == context->length) {
        putchar('\n');
    }
    fflush(stdout);
}

static int __file_seek(void* arg, curl_off_t offset, int origin) {
    struct file_upload_context* context = (struct file_upload_context*)arg;
    if (__file_seek_offset(context->file, offset, origin) != 0) {
        return CURL_SEEKFUNC_FAIL;
    }
    context->uploaded = offset + (origin == SEEK_END ? context->length : origin == SEEK_CUR ? context->uploaded : 0);
    return CURL_SEEKFUNC_OK;
}

static size_t __file_read(char *buffer, size_t size, size_t nitems, void* arg) {
    struct file_upload_context* context = (struct file_upload_context*)arg;
    size_t n = fread(buffer, 1, size * nitems, context->file);
    if (ferror(context->file)) {
        return CURL_READFUNC_ABORT;
    }
    if (n != 0) {
        context->uploaded += (curl_off_t)n;
        __update_progress(context);
    }
    return n;
}

static void __file_finished(void* arg) {
    struct file_upload_context* context = (struct file_upload_context*)arg;
    if (context->file != NULL) {
        fclose(context->file);
        context->file = NULL;
    }
}

static int __upload_package(const char* path, struct __initiate_response* context)
{
    struct chef_request*       request;
    struct file_upload_context fileContext;
    CURLcode                   code;
    curl_mime*                 multipart = NULL;
    curl_mimepart*             part;
    int                        status = -1;
    char                       buffer[1024];
    long                       httpCode;

    status = __file_upload_context_init(&fileContext, path);
    if (status) {
        VLOG_ERROR("chef-client", "__upload_package: failed to open file %s for upload\n", path);
        return status;
    }

    request = chef_request_new(CHEF_CLIENT_API_SECURE, 1);
    if (!request) {
        VLOG_ERROR("chef-client", "__upload_package: failed to create request\n");
        fclose(fileContext.file);
        fileContext.file = NULL;
        return -1;
    }

    status = -EIO;
    if (__get_publish_upload_url(request->curl, context->upload_token, buffer, sizeof(buffer)) != 0) {
        VLOG_ERROR("chef-client", "__upload_package: buffer too small for publish link\n");
        goto cleanup;
    }

    code = curl_easy_setopt(request->curl, CURLOPT_URL, &buffer[0]);
    if (code != CURLE_OK) {
        VLOG_ERROR("chef-client", "__upload_package: failed to set url [%s]\n", request->error);
        goto cleanup;
    }

    multipart = curl_mime_init(request->curl);
    if (multipart == NULL || (part = curl_mime_addpart(multipart)) == NULL ||
        curl_mime_name(part, "file") != CURLE_OK || curl_mime_filedata(part, path) != CURLE_OK ||
        curl_mime_data_cb(part, fileContext.length, __file_read, __file_seek, __file_finished, &fileContext) != CURLE_OK ||
        (part = curl_mime_addpart(multipart)) == NULL || curl_mime_name(part, "filename") != CURLE_OK ||
        curl_mime_data(part, "package.chef", CURL_ZERO_TERMINATED) != CURLE_OK ||
        (part = curl_mime_addpart(multipart)) == NULL || curl_mime_name(part, "submit") != CURLE_OK ||
        curl_mime_data(part, "send", CURL_ZERO_TERMINATED) != CURLE_OK) {
        VLOG_ERROR("chef-client", "__upload_package: failed to prepare multipart upload\n");
        goto cleanup;
    }

    code = curl_easy_setopt(request->curl, CURLOPT_MIMEPOST, multipart);
    if (code != CURLE_OK) {
        VLOG_ERROR("chef-client", "__upload_package: failed to set form file [%s]\n", request->error);
        goto cleanup;
    }

    code = chef_request_execute(request);
    if (fileContext.uploaded > 0 && fileContext.uploaded < fileContext.length) {
        putchar('\n');
        fflush(stdout);
    }
    if (code != CURLE_OK) {
        goto cleanup;
    }

    if (curl_easy_getinfo(request->curl, CURLINFO_RESPONSE_CODE, &httpCode) != CURLE_OK) {
        goto cleanup;
    }
    if (httpCode != 200) {
        status = httpCode == 401 ? -EACCES : -EIO;
        errno = -status;
        VLOG_ERROR("chef-client", "package upload returned HTTP %ld\n", httpCode);
        goto cleanup;
    }
    status = 0;

cleanup:
    if (fileContext.file != NULL) {
        fclose(fileContext.file);
        fileContext.file = NULL;
    }
    if (multipart != NULL) {
        curl_mime_free(multipart);
    }
    chef_request_delete(request);
    return status;
}

enum publish_phase {
    PHASE_NONE,
    PHASE_UPLOADED,
    PHASE_QUEUED,
    PHASE_HASHING,
    PHASE_PUBLISHING,
    PHASE_PUBLISHED,
    PHASE_FAILED
};

static const char* const g_phase_names[] = {
    NULL, "uploaded", "queued", "hashing", "publishing", "published", "failed"
};

struct publish_job {
    struct chef_request* request;
    char*                complete_url;
    char*                status_url;
    int                  revision;
    const char*          channel;
    enum publish_phase   phase;
};

static int __prepare_job(struct publish_job* job, struct chef_publish_params* params, const char* token)
{
    CURL*       curl = job->request->curl;
    const char* base = chefclient_api_base_url();
    char*       key = curl_easy_escape(curl, token, 0);
    char*       channel = curl_easy_escape(curl, params->channel, 0);
    char*       publisher = curl_easy_escape(curl, params->publisher, 0);
    char*       package = curl_easy_escape(curl, params->package, 0);

    if (key != NULL && channel != NULL && publisher != NULL && package != NULL) {
        job->complete_url = curl_maprintf("%s/package/publish/complete?key=%s&channel=%s", base, key, channel);
        job->status_url = curl_maprintf("%s/package/publish/status?publisher=%s&name=%s&revision=%d",
            base, publisher, package, job->revision);
    }
    curl_free(key);
    curl_free(channel);
    curl_free(publisher);
    curl_free(package);
    if (job->complete_url == NULL || job->status_url == NULL) {
        return -ENOMEM;
    }

    // Neither Location nor HTTP redirects may select a destination for our credentials.
    if (curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L) != CURLE_OK ||
        curl_easy_setopt(curl, CURLOPT_TIMEOUT, PUBLISH_REQUEST_TIMEOUT) != CURLE_OK) {
        return -EIO;
    }
    return 0;
}

static int __read_job_state(struct publish_job* job, int submit, long httpCode)
{
    struct chef_request* request = job->request;
    json_t*              body = json_loadb(request->response, request->response_index, JSON_REJECT_DUPLICATES, NULL);
    const char*          state;
    json_int_t           revision;
    json_t*              boundChannel;
    enum publish_phase   phase;
    int                  status = -EINVAL;

    if (json_unpack(body, "{s:I,s:o,s:s}", "revision", &revision, "channel", &boundChannel, "state", &state) != 0 ||
        revision != job->revision) {
        goto cleanup;
    }
    for (phase = PHASE_UPLOADED; phase <= PHASE_FAILED; ++phase) {
        if (strcmp(state, g_phase_names[phase]) == 0) {
            break;
        }
    }
    if (phase > PHASE_FAILED) {
        goto cleanup;
    }
    if (phase == PHASE_UPLOADED) {
        // Only an unbound revision observed after an ambiguous POST can be submitted again.
        if (submit || !json_is_null(boundChannel) || job->phase > PHASE_UPLOADED) {
            goto cleanup;
        }
    } else if (!json_is_string(boundChannel) || strcmp(json_string_value(boundChannel), job->channel) != 0) {
        goto cleanup;
    }
    if (submit && httpCode != (phase >= PHASE_PUBLISHED ? 200 : 202)) {
        goto cleanup;
    }

    if (phase == PHASE_FAILED) {
        const char* code;
        const char* message;
        if (json_unpack(body, "{s:{s:s,s:s}}", "error", "code", &code, "message", &message) != 0 ||
            code[0] == '\0' || message[0] == '\0') {
            goto cleanup;
        }
        fprintf(stderr, "revision %d: failed (%s): %s\n", job->revision, code, message);
    } else if (phase != job->phase) {
        printf("revision %d: %s\n", job->revision, g_phase_names[phase]);
        fflush(stdout);
    }
    job->phase = phase;
    status = 0;

cleanup:
    json_decref(body);
    return status;
}

enum job_request_result {
    JOB_RESPONSE_OK,
    JOB_RESPONSE_RETRY,
    JOB_RESPONSE_REJECTED,
    JOB_RESPONSE_INVALID
};

static enum job_request_result __job_request(struct publish_job* job, int submit, curl_off_t* delay)
{
    struct chef_request* request = job->request;
    CURL*                curl = request->curl;
    curl_off_t           retryAfter = 0;
    long                 httpCode;

    request->response_index = 0;
    request->response[0] = '\0';
    *delay = 1;
    if (curl_easy_setopt(curl, CURLOPT_URL, submit ? job->complete_url : job->status_url) != CURLE_OK ||
        (submit ? curl_easy_setopt(curl, CURLOPT_POSTFIELDS, "") : curl_easy_setopt(curl, CURLOPT_HTTPGET, 1L)) != CURLE_OK) {
        return JOB_RESPONSE_INVALID;
    }
    if (chef_request_execute(request) != CURLE_OK) {
        return JOB_RESPONSE_RETRY;
    }
    if (curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode) != CURLE_OK ||
        curl_easy_getinfo(curl, CURLINFO_RETRY_AFTER, &retryAfter) != CURLE_OK) {
        return JOB_RESPONSE_INVALID;
    }
    if (retryAfter > 0) {
        *delay = retryAfter;
    }
    if (httpCode == 408 || httpCode == 429 || (httpCode >= 500 && httpCode < 600)) {
        VLOG_WARNING("chef-client", "revision %d: %s returned HTTP %ld; checking status\n",
            job->revision, submit ? "completion" : "status lookup", httpCode);
        return JOB_RESPONSE_RETRY;
    }
    if (httpCode != 200 && !(submit && httpCode == 202)) {
        fprintf(stderr, "revision %d: %s returned HTTP %ld\n", job->revision,
            submit ? "completion" : "status lookup", httpCode);
        return httpCode >= 400 && httpCode < 500 ? JOB_RESPONSE_REJECTED : JOB_RESPONSE_INVALID;
    }
    if (__read_job_state(job, submit, httpCode) != 0) {
        fprintf(stderr, "revision %d: invalid %s response for channel %s\n", job->revision,
            submit ? "completion" : "status", job->channel);
        return JOB_RESPONSE_INVALID;
    }
    return JOB_RESPONSE_OK;
}

static int __wait_for_poll(curl_off_t seconds)
{
    while (seconds > 0) {
        unsigned int chunk = seconds > 60 ? 60 : (unsigned int)seconds;
        if (platform_sleep(chunk * 1000) != 0) {
            return -1;
        }
        seconds -= chunk;
    }
    return 0;
}

static int __wait_for_publication(struct publish_job* job)
{
    int failures = 0;
    int submit = 1;

    for (;;) {
        curl_off_t              delay;
        enum job_request_result result = __job_request(job, submit, &delay);
        if (result == JOB_RESPONSE_RETRY || (submit && result == JOB_RESPONSE_INVALID)) {
            unsigned int backoff;
            if (++failures >= PUBLISH_MAX_FAILURES || delay > PUBLISH_MAX_RETRY_DELAY) {
                break;
            }
            backoff = 1U << (failures - 1);
            if (delay < backoff) {
                delay = backoff;
            }
            submit = 0;
        } else if (result != JOB_RESPONSE_OK) {
            if (submit && result == JOB_RESPONSE_REJECTED) {
                return -EIO;
            }
            break;
        } else if (job->phase == PHASE_PUBLISHED) {
            return 0;
        } else if (job->phase == PHASE_FAILED) {
            return -EIO;
        } else if (job->phase == PHASE_UPLOADED) {
            // Do not reset failures until the server confirms durable acceptance.
            submit = 1;
        } else {
            submit = 0;
            failures = 0;
        }
        if (__wait_for_poll(delay) != 0) {
            break;
        }
    }

    fprintf(stderr, "revision %d: status unknown. Check with an authenticated GET %s; do not re-upload.\n",
        job->revision, job->status_url);
    return -EIO;
}

static int __publish_complete(struct chef_publish_params* params, const struct __initiate_response* context)
{
    struct publish_job job = { .revision = context->revision, .channel = params->channel };
    int                status;

    job.request = chef_request_new(CHEF_CLIENT_API_SECURE, 1);
    if (job.request == NULL) {
        fprintf(stderr, "could not prepare completion for revision %d\n", job.revision);
        return -ENOMEM;
    }
    status = __prepare_job(&job, params, context->upload_token);
    if (status == 0) {
        status = __wait_for_publication(&job);
    } else {
        fprintf(stderr, "could not prepare completion for revision %d\n", job.revision);
    }
    curl_free(job.status_url);
    curl_free(job.complete_url);
    chef_request_delete(job.request);
    return status;
}

int chefclient_pack_publish(struct chef_publish_params* params, const char* path)
{
    struct __initiate_response context = { NULL, 0 };
    json_t*                    request;
    int                        status;

    request = __create_publish_request(params, path);
    if (!request) {
        VLOG_ERROR("chef-client", "chefclient_pack_publish: failed to create publish request\n");
        status = -1;
        goto cleanup;
    }

    status = __publish_request(request, &context);
    json_decref(request);
    if (status) {
        if (status != -1) {
            errno = -status;
        }
        VLOG_ERROR("chef-client", "chefclient_pack_publish: failed to initiate publish process\n");
        goto cleanup;
    }

    VLOG_TRACE("chef-client", "created revision %i, uploading...\n", context.revision);

    status = __upload_package(path, &context);
    if (status) {
        if (status != -1) {
            errno = -status;
        }
        VLOG_ERROR("chef-client", "chefclient_pack_publish: failed to upload the package for publishing\n");
        goto cleanup;
    }

    VLOG_TRACE("chef-client", "upload complete, publishing revision %i to %s...\n", context.revision, params->channel);

    status = __publish_complete(params, &context);

cleanup:
    free((void*)context.upload_token);
    return status;
}
