#include "pxa_esp_store_download.h"
#include "pxa_esp_package_limits.h"

#if defined(ESP_PLATFORM)
#include "sdkconfig.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "pxa_esp_http_exchange.h"
#include "pxa_esp_wifi_transfer.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "pxa_esp_store_cache.h"
#include "pxa_esp_volumes.h"
#include "pxa/container.h"
#include "pxa/pxa_container_stream.h"
#include "pxa/posix/pxa_posix_fs.h"
#include "mbedtls/md.h"
#include "mbedtls/ssl.h"
#include "pxa/pxa_host.h"
#include "pxa/status.h"

#ifndef CONFIG_PXA_STORE_ORIGIN
#define CONFIG_PXA_STORE_ORIGIN "https://app.doit.am"
#endif

typedef struct {
    FILE *file;
    pxa_host_container_stream_t *stream;
    pxa_esp_store_job_t *job;
    mbedtls_md_context_t sha;
    uint64_t received;
    uint64_t expected;
    uint64_t progress_base;
    uint64_t feed_us;
    uint8_t hash_enabled;
    pxa_status_t status;
} download_sink_t;

int pxa_esp_store_job_decode_identity(pxa_esp_store_job_t *job,const uint8_t *payload,size_t size) {
    if(!job || !payload || size<32 || !pxa_esp_store_job_decode(job,payload+32,size-32))return 0;
    memcpy(job->expected_root,payload,32);job->has_expected_root=1;return 1;
}
int pxa_esp_store_job_decode(pxa_esp_store_job_t *job,
                             const uint8_t *payload, size_t size) {
    static const char prefix[] = "/api/v2/artifacts/";
    static const char suffix[] = "/download?expires=";
    static const char signature[] = "&signature=";
    size_t offset;
    size_t app_size;
    size_t ticket_size;
    if (job == NULL || payload == NULL || size < 43u) return 0;
    job->has_expected_root=0;
    app_size = payload[0];
    ticket_size = (size_t)payload[1] | ((size_t)payload[2] << 8);
    if (app_size == 0 || app_size > 64 || ticket_size >= sizeof(job->ticket) ||
        size != 43u + app_size + ticket_size) return 0;
    job->size = 0;
    for (size_t index = 0; index < 8u; ++index)
        job->size |= (uint64_t)payload[3u + index] << (index * 8u);
    if (job->size == 0 || job->size > PXA_STORE_DOWNLOAD_MAX_BYTES) return 0;
    memcpy(job->digest, payload + 11u, 32u);
    memcpy(job->app_id, payload + 43u, app_size);
    job->app_id[app_size] = '\0';
    for (size_t index = 0; index < app_size; ++index) {
        const char byte = job->app_id[index];
        if (!((byte >= 'a' && byte <= 'z') || (byte >= '0' && byte <= '9') ||
              byte == '.' || byte == '_' || byte == '-')) return 0;
    }
    memcpy(job->ticket, payload + 43u + app_size, ticket_size);
    job->ticket[ticket_size] = '\0';
    if (memcmp(job->ticket, prefix, sizeof(prefix) - 1u) != 0) return 0;
    offset = sizeof(prefix) - 1u;
    if (job->ticket[offset] < '0' || job->ticket[offset] > '9') return 0;
    while (job->ticket[offset] >= '0' && job->ticket[offset] <= '9') ++offset;
    if (strncmp(job->ticket + offset, suffix, sizeof(suffix) - 1u) != 0) return 0;
    offset += sizeof(suffix) - 1u;
    if (job->ticket[offset] < '0' || job->ticket[offset] > '9') return 0;
    while (job->ticket[offset] >= '0' && job->ticket[offset] <= '9') ++offset;
    if (strncmp(job->ticket + offset, signature, sizeof(signature) - 1u) != 0)
        return 0;
    offset += sizeof(signature) - 1u;
    if (ticket_size - offset != 64u) return 0;
    for (; offset < ticket_size; ++offset) {
        const char byte = job->ticket[offset];
        if (!((byte >= 'a' && byte <= 'f') || (byte >= '0' && byte <= '9')))
            return 0;
    }
    return 1;
}

static esp_err_t download_event(esp_http_client_event_t *event) {
    download_sink_t *sink = (download_sink_t *)event->user_data;
    size_t length;
    if (event->event_id == HTTP_EVENT_ON_DATA) pxa_esp_http_exchange_yield(event);
    /* Stop writes immediately. The current read may still deliver data after
     * a failure; download_stopped() ends the exchange right after it. The
     * worker owns close/unlink, never another task racing this FILE. */
    if (sink->job != NULL && __atomic_load_n(&sink->job->cancelled, __ATOMIC_ACQUIRE)) {
        sink->status = PXA_STATUS_CANCELLED;
        return ESP_FAIL;
    }
    if (event->event_id != HTTP_EVENT_ON_DATA || event->data_len <= 0)
        return ESP_OK;
    length = (size_t)event->data_len;
    if (sink->status != PXA_STATUS_OK) return ESP_FAIL;
    if (length > sink->expected - sink->received) {
        sink->status = PXA_STATUS_IO_ERROR;
        return ESP_FAIL;
    }
    const int64_t start = esp_timer_get_time();
    if (sink->stream)
        sink->status = pxa_host_container_stream_feed(sink->stream, event->data, length);
    else if (fwrite(event->data, 1, length, sink->file) != length)
        sink->status = errno == ENOSPC ? PXA_STATUS_QUOTA_EXCEEDED : PXA_STATUS_IO_ERROR;
    if (sink->status == PXA_STATUS_OK && sink->hash_enabled &&
            mbedtls_md_update(&sink->sha, event->data, length) != 0)
        sink->status = PXA_STATUS_INTERNAL;
    sink->feed_us += (uint64_t)(esp_timer_get_time() - start);
    if (sink->status != PXA_STATUS_OK) return ESP_FAIL;
    sink->received += length;
    if (sink->job != NULL && sink->expected != 0u) {
        uint64_t total=sink->job->total_bytes?sink->job->total_bytes:sink->expected;
        uint8_t percent = (uint8_t)((sink->progress_base+sink->received) * 100u / total);
        if (percent >= sink->job->reported_percent + 5u ||
            sink->received == sink->expected) {
            sink->job->downloaded_bytes = sink->progress_base+sink->received;
            sink->job->reported_percent = percent;
            sink->job->notify(sink->job, 4u);
        }
    }
    return ESP_OK;
}

/* Read at most the signed metadata prefix. A server cannot turn preflight
 * into an unbounded allocation or a full container download. */
#define METADATA_MAX (PXA_ESP_SIGNED_MANIFEST_MAX_BYTES+PXA_CONTAINER_HEADER_BYTES+216u)
static int cancelled(const pxa_esp_store_job_t *job) {
    return __atomic_load_n(&job->cancelled,__ATOMIC_ACQUIRE);
}
static bool download_stopped(void *context) {
    const download_sink_t *sink=context;
    return sink->status!=PXA_STATUS_OK || cancelled(sink->job);
}
static esp_err_t download_body(esp_http_client_handle_t client,download_sink_t *sink) {
    pxa_esp_http_exchange_t exchange={.scratch_bytes=4096,.idle_ms=30000,
        .stopped=download_stopped,.context=sink};
    exchange.scratch=heap_caps_malloc((size_t)exchange.scratch_bytes,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if(!exchange.scratch)return ESP_ERR_NO_MEM;
    esp_err_t error=pxa_esp_http_exchange(client,&exchange);
    heap_caps_free(exchange.scratch);
    return error;
}
/* The client reports 0 before a response and -1 when the headers never came. */
static bool transient_http(int code) {
    return code <= 0 || code == 408 || code == 502 || code == 503 || code == 504;
}
static pxa_status_t transport_failure(esp_http_client_handle_t client,esp_err_t error,bool *retry) {
    int tls_error=0,tls_flags=0;
    if(client)(void)esp_http_client_get_and_clear_last_tls_error(client,&tls_error,&tls_flags);
    ESP_LOGW("PxaStore","HTTPS connection failed: esp=%d tls=%d flags=%d",(int)error,tls_error,tls_flags);
    if(!client || error==ESP_ERR_NO_MEM || tls_error==MBEDTLS_ERR_SSL_ALLOC_FAILED ||
        tls_error==-MBEDTLS_ERR_SSL_ALLOC_FAILED)return PXA_STATUS_RESOURCE_LIMIT;
    /* TLS verification and allocator failures are not repaired by repeating a
     * GET. Connection failures without a TLS diagnostic include DNS/socket
     * failures, for which one new connection can recover. */
    *retry=tls_error==0 && tls_flags==0;
    return error==ESP_ERR_TIMEOUT?PXA_STATUS_TIMED_OUT:PXA_STATUS_IO_ERROR;
}
static __attribute__((noinline)) pxa_status_t read_metadata_once(pxa_esp_store_job_t *job,const char *url,
    uint64_t expected_bytes,uint8_t cached,uint8_t *prefix,size_t *bytes,bool *retry) {
    FILE *file=NULL;esp_http_client_handle_t client=NULL;pxa_container_header_t header;
    esp_http_client_config_t config={.method=HTTP_METHOD_GET,.timeout_ms=30000,
        .disable_auto_redirect=true,.crt_bundle_attach=esp_crt_bundle_attach,.buffer_size=1024};
    pxa_status_t status=PXA_STATUS_IO_ERROR;size_t have=0,need=PXA_CONTAINER_HEADER_BYTES;
    char metadata_url[512];
    if(cached)file=fopen(job->path,"rb");
    else {
        const char *suffix=strstr(url,"/download?expires=");
        if(!suffix || snprintf(metadata_url,sizeof(metadata_url),"%.*s/install-metadata%s",
            (int)(suffix-url),url,suffix+9)>=(int)sizeof(metadata_url))return PXA_STATUS_INVALID_ARGUMENT;
        config.url=metadata_url;client=esp_http_client_init(&config);
        esp_err_t opened=client?esp_http_client_open(client,0):ESP_ERR_NO_MEM;
        if(opened!=ESP_OK) {status=transport_failure(client,opened,retry);goto done;}
        int64_t length=esp_http_client_fetch_headers(client);
        if(esp_http_client_get_status_code(client)==404) {
            /* Older stores can serve the same bounded prefix from the
             * container. Read only that prefix, then close the response. */
            esp_http_client_cleanup(client);config.url=url;client=esp_http_client_init(&config);
            /* The metadata URL is no longer needed; reuse its buffer for the
             * bounded fallback range instead of growing this worker frame. */
            (void)snprintf(metadata_url,sizeof(metadata_url),"bytes=0-%u",(unsigned)(METADATA_MAX-1u));
            if(!client) {status=transport_failure(NULL,ESP_ERR_NO_MEM,retry);goto done;}
            if(esp_http_client_set_header(client,"Range",metadata_url)!=ESP_OK)goto done;
            opened=esp_http_client_open(client,0);
            if(opened!=ESP_OK) {status=transport_failure(client,opened,retry);goto done;}
            (void)esp_http_client_fetch_headers(client);
            int code=esp_http_client_get_status_code(client);
            if(code!=200 && code!=206) {*retry=transient_http(code);goto done;}
        } else {
            int code=esp_http_client_get_status_code(client);
            if(code!=200) {*retry=transient_http(code);goto done;}
            if(length>(int64_t)METADATA_MAX)goto done;
        }
    }
    if(!file && !client)goto done;
    for(;;) {
        if(cancelled(job)) {status=PXA_STATUS_CANCELLED;goto done;}
        while(have<need) {
            int got=file?(int)fread(prefix+have,1,need-have,file):esp_http_client_read(client,(char *)prefix+have,(int)(need-have));
            if(got<=0) {*retry=client!=NULL;status=PXA_STATUS_IO_ERROR;goto done;}
            have+=(size_t)got;
            if(cancelled(job)) {status=PXA_STATUS_CANCELLED;goto done;}
        }
        if(need!=PXA_CONTAINER_HEADER_BYTES)break;
        uint64_t declared=expected_bytes?expected_bytes:pxa_read_u64(prefix+48);
        if(!declared || declared>PXA_STORE_DOWNLOAD_MAX_BYTES) {status=PXA_STATUS_LIMIT_EXCEEDED;goto done;}
        status=pxa_container_header_parse((pxa_bytes_t){prefix,have},declared,&header);
        if(status!=PXA_STATUS_OK)goto done;
        if(header.index_offset>METADATA_MAX || header.index_offset<=have) {status=PXA_STATUS_RESOURCE_LIMIT;goto done;}
        need=(size_t)header.index_offset;
    }
    *bytes=have;status=PXA_STATUS_OK;
 done:
    if(file)fclose(file);
    if(client)esp_http_client_cleanup(client);
    return status;
}
static pxa_status_t read_metadata(pxa_esp_store_job_t *job,const char *url,
    uint64_t expected_bytes,uint8_t cached,uint8_t *prefix,size_t *bytes) {
    bool retry=false;
    pxa_status_t status=read_metadata_once(job,url,expected_bytes,cached,prefix,bytes,&retry);
    if(retry && !cancelled(job)) {
        ESP_LOGW("PxaStore","Retrying interrupted metadata request");
        status=read_metadata_once(job,url,expected_bytes,cached,prefix,bytes,&retry);
    }
    return cancelled(job)?PXA_STATUS_CANCELLED:status;
}
static __attribute__((noinline)) pxa_status_t create_cache_directory(uint64_t epoch) {
    char path[384];struct stat st;
    pxa_status_t status=pxa_esp_storage_volume_path(epoch,path,sizeof(path));if(status!=PXA_STATUS_OK)return status;
    const char *parts[]={"/PXA","/cache","/store"};
    for(size_t i=0;i<3;++i) {
        if(strlen(path)+strlen(parts[i])>=sizeof(path))return PXA_STATUS_LIMIT_EXCEEDED;
        strcat(path,parts[i]);
        if(mkdir(path,0700) && errno!=EEXIST)return PXA_STATUS_IO_ERROR;
        if(stat(path,&st) || !S_ISDIR(st.st_mode))return PXA_STATUS_BAD_STATE;
    }
    return PXA_STATUS_OK;
}
/* Close transport and crypto before entering the filesystem coordinator.
 * This separate frame is also retired before the SDK/FAT call depth. */
static __attribute__((noinline)) pxa_status_t download_file_once(pxa_esp_store_job_t *job,const char *url,
    uint64_t epoch,uint64_t bytes,const uint8_t *expected_digest,uint64_t progress_base,uint8_t streaming,
    char *path,size_t path_bytes,char *filename,size_t filename_bytes,bool *retry) {
    download_sink_t sink={0};esp_http_client_handle_t client=NULL;int descriptor=-1,owned=0;
    uint8_t digest[32];pxa_status_t status=create_cache_directory(epoch);
    path[0]=0;mbedtls_md_init(&sink.sha);
    if(status!=PXA_STATUS_OK)goto done;
    for(unsigned attempt=0;attempt<8;++attempt) {
        snprintf(filename,filename_bytes,".store-%08lx.pxa",(unsigned long)esp_random());
        status=pxa_esp_store_cache_path(epoch,filename,path,path_bytes);
        if(status!=PXA_STATUS_OK)goto done;
        if(streaming) {
            snprintf(filename,filename_bytes,".stream-%08lx",(unsigned long)esp_random());
            char *tail=strrchr(path,'/');
            memcpy(tail+1,filename,strlen(filename)+1);
            errno=0; /* A failure without a system call must not look like a name clash. */
            status=pxa_host_container_stream_begin(path,bytes,expected_digest,&sink.stream);
            if(status==PXA_STATUS_OK)break;
            if(errno!=EEXIST)goto done;
            continue;
        }
        descriptor=open(path,O_CREAT|O_EXCL|O_WRONLY,0600);
        if(descriptor>=0 || errno!=EEXIST)break;
    }
    if(streaming) {
        if(!sink.stream) {path[0]=0;status=PXA_STATUS_IO_ERROR;goto done;}
        owned=1;
    } else {
        if(descriptor<0) {path[0]=0;status=PXA_STATUS_IO_ERROR;goto done;}
        owned=1;sink.file=fdopen(descriptor,"wb");
        if(!sink.file) {status=PXA_STATUS_IO_ERROR;goto done;}descriptor=-1;
    }
    sink.expected=bytes;sink.job=job;sink.progress_base=progress_base;sink.hash_enabled=expected_digest!=NULL && !streaming;
    if(sink.hash_enabled && (mbedtls_md_setup(&sink.sha,mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),0) || mbedtls_md_starts(&sink.sha))) {
        status=PXA_STATUS_RESOURCE_LIMIT;goto done;
    }
    esp_http_client_config_t config={.url=url,.method=HTTP_METHOD_GET,.timeout_ms=30000,
        .disable_auto_redirect=true,.crt_bundle_attach=esp_crt_bundle_attach,.event_handler=download_event,
        .user_data=&sink,.buffer_size=4096};
    client=esp_http_client_init(&config);
    /* Keep the radio awake during the approved bulk transfer. Modem sleep
     * can starve a small TLS receive window long enough to time out. Restore
     * the previous policy before commit, including failed/cancelled transfers;
     * non-Wi-Fi transports simply skip this optional optimization. */
    const bool wifi_lease = client && pxa_esp_wifi_transfer_acquire();
    const int64_t transfer_start = esp_timer_get_time();
    esp_err_t fetched=client?download_body(client,&sink):ESP_FAIL;
    if (wifi_lease) pxa_esp_wifi_transfer_release();
    ESP_LOGI("PxaStore","Package transfer: bytes=%llu elapsed_ms=%llu feed_ms=%llu",
        (unsigned long long)sink.received,
        (unsigned long long)(esp_timer_get_time()-transfer_start)/1000,
        (unsigned long long)sink.feed_us/1000);
    status=PXA_STATUS_IO_ERROR;
    if(cancelled(job)) {status=PXA_STATUS_CANCELLED;goto done;}
    if(client) {
        int code=esp_http_client_get_status_code(client);
        if(code>0 && code!=200) {*retry=transient_http(code);goto done;}
    }
    if(sink.status!=PXA_STATUS_OK) {status=sink.status;goto done;}
    if(!client || fetched!=ESP_OK) {status=transport_failure(client,fetched,retry);goto done;}
    if(esp_http_client_get_status_code(client)!=200) {*retry=true;goto done;}
    if(sink.received!=bytes) {*retry=true;goto done;}
    if(sink.hash_enabled && (mbedtls_md_finish(&sink.sha,digest) || memcmp(digest,expected_digest,32)))goto done;
    if(streaming) {
        status=pxa_host_container_stream_finish(sink.stream);
        if(status!=PXA_STATUS_OK)goto done;
    } else {
        if(fflush(sink.file) || fsync(fileno(sink.file)))goto done;
        int closed=fclose(sink.file);sink.file=NULL;
        if(closed)goto done;
    }
    status=PXA_STATUS_OK;
done:
    if(client)esp_http_client_cleanup(client);
    pxa_host_container_stream_close(sink.stream);
    mbedtls_md_free(&sink.sha);
    if(sink.file)fclose(sink.file);
    if(descriptor>=0)close(descriptor);
    if(status!=PXA_STATUS_OK && owned) {if(!streaming)unlink(path);path[0]=0;}
    return status;
}
static pxa_status_t download_file(pxa_esp_store_job_t *job,const char *url,
    uint64_t epoch,uint64_t bytes,const uint8_t *expected_digest,uint64_t progress_base,uint8_t streaming,
    char *path,size_t path_bytes,char *filename,size_t filename_bytes) {
    bool retry=false;
    pxa_status_t status=download_file_once(job,url,epoch,bytes,expected_digest,progress_base,streaming,
        path,path_bytes,filename,filename_bytes,&retry);
    if(retry && !cancelled(job)) {
        ESP_LOGW("PxaStore","Retrying interrupted package transfer");
        job->downloaded_bytes=progress_base;
        job->reported_percent=(uint8_t)(progress_base*100u/job->total_bytes);
        job->notify(job,4u);
        status=download_file_once(job,url,epoch,bytes,expected_digest,progress_base,streaming,
            path,path_bytes,filename,filename_bytes,&retry);
    }
    return status;
}
void pxa_esp_store_run_job(void *context) {
    pxa_esp_store_job_t *job=context;
    uint8_t *prefix=NULL;size_t prefix_bytes=0;char url[512]={0},resource_filename[24];
    uint8_t stream_app=0,stream_resources=0;
    int attempted_install=0,owned_file=0;uint64_t retained_epoch=0,retained_media_epoch=0;
    const char *origin=CONFIG_PXA_STORE_ORIGIN;size_t origin_size=strlen(origin);
    job->status=PXA_STATUS_IO_ERROR;job->resource_path[0]=0;job->total_bytes=job->size;
    job->keep_file=job->separate==2;
    if(cancelled(job)) {job->status=PXA_STATUS_CANCELLED;goto done;}
    if(job->separate==2) {
        job->keep_file=1;job->status=pxa_esp_volumes_retain(job->cache_epoch);
        if(job->status!=PXA_STATUS_OK)goto done;
        retained_epoch=job->cache_epoch;
    } else if(origin_size<9 || strncmp(origin,"https://",8) || strchr(origin+8,'/') || strchr(origin+8,'?') ||
        snprintf(url,sizeof(url),"%s%s",origin,job->ticket)>=(int)sizeof(url)) {
        job->status=PXA_STATUS_INVALID_ARGUMENT;goto done;
    }
    prefix=heap_caps_malloc(METADATA_MAX,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if(!prefix) {job->status=PXA_STATUS_RESOURCE_LIMIT;goto done;}
    job->status=read_metadata(job,url,job->size,job->separate==2,prefix,&prefix_bytes);
    if(job->status!=PXA_STATUS_OK)goto done;
    stream_app=job->separate==0 && pxa_read_u16(prefix+6)==2;
    uint64_t transfer_bytes=stream_app?prefix_bytes+pxa_read_u32(prefix+56):job->size;
    job->status=pxa_esp_package_store_prepare_install(prefix,prefix_bytes,job->size,
        job->separate==2?0:transfer_bytes,job->separate==1,job->has_expected_root?job->expected_root:NULL,job->app_id,&job->preview,&job->placement);
    if(job->status!=PXA_STATUS_OK)goto done;
    if(job->placement.requires_resources) {
        if(job->separate==1) {job->status=PXA_STATUS_UNSUPPORTED;goto done;}
        if(job->separate==2)job->status=pxa_esp_package_store_prepare_resources(&job->placement,NULL,0,0,0);
        else {
            const char *tail=strstr(url,"/download?expires=");
            if(!tail || snprintf(job->resource_url,sizeof(job->resource_url),"%.*s/resources%s",
                (int)(tail-url),url,tail)>=(int)sizeof(job->resource_url)) {job->status=PXA_STATUS_INVALID_ARGUMENT;goto done;}
            job->status=read_metadata(job,job->resource_url,0,0,prefix,&prefix_bytes);
            if(job->status==PXA_STATUS_OK) {
                uint64_t bytes=pxa_read_u64(prefix+48);
                stream_resources=pxa_read_u16(prefix+6)==2;
                uint64_t transfer=stream_resources?prefix_bytes+pxa_read_u32(prefix+56):bytes;
                job->status=pxa_esp_package_store_prepare_resources(&job->placement,prefix,prefix_bytes,bytes,transfer);
            }
        }
        if(job->status!=PXA_STATUS_OK)goto done;
    }
    heap_caps_free(prefix);prefix=NULL;
    job->approved=0;job->notify(job,1);(void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
    if(cancelled(job)) {job->status=PXA_STATUS_CANCELLED;goto done;}
    if(!job->approved) {job->status=PXA_STATUS_DENIED;goto done;}
    job->status=pxa_esp_package_store_reserve_install(&job->placement,job->placement.selected);
    if(job->status!=PXA_STATUS_OK)goto done;
    if(job->separate!=2) {
        job->cache_epoch=job->placement.plan.app_mount_epoch;
        job->status=pxa_esp_volumes_retain(job->cache_epoch);if(job->status!=PXA_STATUS_OK)goto done;
        retained_epoch=job->cache_epoch;
    }
    if(job->placement.requires_resources) {
        uint64_t epoch=job->placement.media_choices[job->placement.media_selected].volume.mount_epoch;
        job->status=pxa_esp_volumes_retain(epoch);if(job->status!=PXA_STATUS_OK)goto done;
        retained_media_epoch=epoch;
        if(!job->placement.media_choices[job->placement.media_selected].reuse)
            job->total_bytes+=job->placement.resource_container_bytes;
    }
    if(job->separate!=2) {
        /* Approval and placement are final: publish the actual transfer
         * budget before connecting, so the Guest stops waiting for approval
         * even on a slow TLS connection or before the first 5% notification. */
        job->downloaded_bytes=0;job->notify(job,4u);
        job->status=download_file(job,url,job->cache_epoch,job->size,job->digest,0,stream_app,
            job->path,sizeof(job->path),job->filename,sizeof(job->filename));
        if(job->status!=PXA_STATUS_OK)goto done;
        owned_file=1;
    }
    if(cancelled(job)) {job->status=PXA_STATUS_CANCELLED;goto done;}
    if(job->placement.requires_resources && !job->placement.media_choices[job->placement.media_selected].reuse) {
        job->status=download_file(job,job->resource_url,retained_media_epoch,job->placement.resource_container_bytes,NULL,job->size,stream_resources,
            job->resource_path,sizeof(job->resource_path),resource_filename,sizeof(resource_filename));
        if(job->status!=PXA_STATUS_OK)goto done;
        if(cancelled(job)) {job->status=PXA_STATUS_CANCELLED;goto done;}
    }
    if(job->separate!=1) {
        /* The runtime owner releases an updating Store's activation lease
         * before replacing its package. Never bypass the installer's busy
         * check while the old Guest can still access its home. */
        job->notify(job,5u);(void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
        if(cancelled(job)) {job->status=PXA_STATUS_CANCELLED;goto done;}
    }
    if(job->resource_path[0]) {
        /* The application signature binds the resource manifest, and the
         * SDK authenticates both resource signatures and every decoded file.
         * No unsigned HTTP header becomes a resource trust credential. */
        job->status=pxa_esp_package_store_commit_resources(job->resource_path,&job->placement);
        if(job->status!=PXA_STATUS_OK)goto done;
        if(stream_resources) {
            /* Same-volume installation adopts the private directory. A
             * missing source is expected after that ownership transfer. */
            pxa_status_t removed=pxa_posix_fs_remove_tree(job->resource_path);
            if(removed!=PXA_STATUS_OK && removed!=PXA_STATUS_NOT_FOUND) {job->status=removed;goto done;}
        } else if(unlink(job->resource_path)!=0) {job->status=PXA_STATUS_IO_ERROR;goto done;}
        job->resource_path[0]=0;
    }
    if(cancelled(job)) {job->status=PXA_STATUS_CANCELLED;goto done;}
    if(job->separate==1) {
        job->status=PXA_STATUS_OK;job->keep_file=1;
        job->notify(job,3);(void)ulTaskNotifyTake(pdTRUE,portMAX_DELAY);
    } else {
        attempted_install=1;job->status=pxa_esp_package_store_commit_install(job->path,&job->placement);
        if(job->status==PXA_STATUS_OK)job->keep_file=0;
    }
done:
    heap_caps_free(prefix);
    if(job->resource_path[0]) {if(stream_resources)pxa_posix_fs_remove_tree(job->resource_path);else unlink(job->resource_path);}
    if(!job->keep_file && job->path[0] && (owned_file || job->separate==2)) {if(stream_app)pxa_posix_fs_remove_tree(job->path);else unlink(job->path);}
    if(job->placement.plan.reserved) {
        pxa_esp_storage_release_plan(&job->placement.plan);
        pxa_esp_storage_refresh_volume(job->placement.plan.app_mount_epoch);
        if(retained_media_epoch && retained_media_epoch!=job->placement.plan.app_mount_epoch)
            pxa_esp_storage_refresh_volume(retained_media_epoch);
    }
    if(retained_media_epoch)pxa_esp_volumes_release(retained_media_epoch);
    if(retained_epoch)pxa_esp_volumes_release(retained_epoch);
    ESP_LOGI("PxaStore","Transfer completed: status=%ld install=%d stack_spare=%u",(long)job->status,attempted_install,
        (unsigned)(uxTaskGetStackHighWaterMark(NULL)*sizeof(StackType_t)));
    job->notify(job,2);
}

void pxa_esp_store_worker(void *context) {
    pxa_esp_store_run_job(context);
    vTaskDelete(NULL);
}
#endif
