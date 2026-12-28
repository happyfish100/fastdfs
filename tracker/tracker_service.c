/**
* Copyright (C) 2008 Happy Fish / YuQing
*
* FastDFS may be copied only under the terms of the GNU General
* Public License V3, which may be found in the FastDFS source kit.
* Please visit the FastDFS Home Page http://www.fastken.com/ for more detail.
**/

//tracker_service.c

#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include "fdfs_define.h"
#include "fastcommon/base64.h"
#include "fastcommon/logger.h"
#include "fdfs_global.h"
#include "fastcommon/sockopt.h"
#include "fastcommon/shared_func.h"
#include "fastcommon/pthread_func.h"
#include "fastcommon/sched_thread.h"
#include "fastcommon/fc_atomic.h"
#include "sf/sf_service.h"
#include "sf/sf_nio.h"
#include "tracker_types.h"
#include "tracker_global.h"
#include "tracker_mem.h"
#include "tracker_func.h"
#include "tracker_proto.h"
#include "tracker_relationship.h"
#include "fdfs_shared_func.h"
#include "tracker_service.h"

#define PKG_LEN_PRINTF_FORMAT  "%d"

#define tracker_check_reserved_space(pGroup) \
	fdfs_check_reserved_space(pGroup, &g_storage_reserved_space)

#define tracker_check_reserved_space_trunk(pGroup) \
	fdfs_check_reserved_space_trunk(pGroup, &g_storage_reserved_space)

#define tracker_check_reserved_space_path(total_mb, free_mb, avg_mb) \
	fdfs_check_reserved_space_path(total_mb, free_mb, avg_mb, \
				&g_storage_reserved_space)

static pthread_mutex_t lb_thread_lock;

static volatile int lock_by_client = 0;

static void tracker_find_max_free_space_group();

static int tracker_deal_task(struct fast_task_info *pTask, const int stage);

static void task_finish_clean_up(struct fast_task_info *pTask)
{
	TrackerClientInfo *pClientInfo;

	pClientInfo = (TrackerClientInfo *)pTask->arg;
	if (pClientInfo->pGroup != NULL)
    {
        if (pClientInfo->pStorage != NULL)
        {
            tracker_mem_offline_store_server(pClientInfo->pGroup,
                    pClientInfo->pStorage);
            pClientInfo->pStorage = NULL;
        }

        pClientInfo->pGroup = NULL;
    }
    else if (pClientInfo->peer_tracker != NULL)
    {
        pClientInfo->peer_tracker = NULL;
    }

    if (pClientInfo->finish_callback != NULL) {
        pClientInfo->finish_callback(pTask);
        pClientInfo->finish_callback = NULL;
    }
    pClientInfo->chg_count.tracker_leader = 0;
    pClientInfo->config_chg_count = 0;

    sf_task_finish_clean_up(pTask);
}

static int sock_accept_done_callback(struct fast_task_info *task,
        const in_addr_64_t client_addr, const bool bInnerPort)
{
    if (g_allow_ip_count >= 0)
    {
        if (bsearch(&client_addr, g_allow_ip_addrs,
                    g_allow_ip_count, sizeof(in_addr_64_t),
                    cmp_by_ip_addr_t) == NULL)
        {
            logError("file: "__FILE__", line: %d, "
                    "ip addr %s is not allowed to access",
                    __LINE__, task->client_ip);
            return EPERM;
        }
    }

    return 0;
}

int tracker_service_init()
{
    int result;

    if ((result=init_pthread_lock(&lb_thread_lock)) != 0)
    {
        return result;
    }

    result = sf_service_init("tracker", NULL, NULL,
            sock_accept_done_callback, fdfs_set_body_length, NULL,
            tracker_deal_task, task_finish_clean_up, NULL, 1000,
            sizeof(TrackerHeader), sizeof(TrackerClientInfo));
    sf_enable_thread_notify(false);
    return result;
}

void tracker_service_destroy()
{
    while (SF_G_ALIVE_THREAD_COUNT != 0)
    {
        sleep(1);
    }
    pthread_mutex_destroy(&lb_thread_lock);
}

/*
storage server list
*/
static int tracker_check_and_sync(struct fast_task_info *pTask,
			const int status)
{
	FDFSStorageDetail **ppServer;
	FDFSStorageDetail **ppEnd;
	FDFSStorageDetail *pServer;
	FDFSStorageBrief *pDestServer;
	TrackerClientInfo *pClientInfo;
    int tracker_leader_chg_count;
    int trunk_chg_count;
    int group_chg_count;
    int config_chg_count;
	char *pFlags;
	char *p;

	pClientInfo = (TrackerClientInfo *)pTask->arg;
	if (status != 0 || pClientInfo->pGroup == NULL)
	{
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return status;
	}

	p = pTask->send.ptr->data + sizeof(TrackerHeader);
	pFlags = p++;
	*pFlags = 0;
	if (g_if_leader_self)
    {
        if (pClientInfo->config_chg_count != g_tracker_config_chg_count)
        {
            char reserved_space_str[32];
            int config_len;

            config_chg_count = g_tracker_config_chg_count;
            *pFlags |= FDFS_CHANGE_FLAG_CONFIG_ITEMS;

            fdfs_storage_reserved_space_to_string(
                    &g_storage_reserved_space,
                    reserved_space_str);
            config_len = sprintf(p + 2, "reserved_storage_space=%s\n",
                    reserved_space_str);
            short2buff(config_len, p);
            p += 2 + config_len;

            pClientInfo->config_chg_count = config_chg_count;
        }

        tracker_leader_chg_count = g_tracker_leader_chg_count;
        if (pClientInfo->chg_count.tracker_leader !=
                tracker_leader_chg_count)
        {
            TrackerClusterServer *leader;

            *pFlags |= FDFS_CHANGE_FLAG_TRACKER_LEADER;

            pDestServer = (FDFSStorageBrief *)p;
            memset(p, 0, sizeof(FDFSStorageBrief));

            leader = g_tracker_servers.leader;
            if (leader != NULL)
            {
                ConnectionInfo *conn;
                conn = leader->server.connections;
                fc_strlcpy(pDestServer->id, conn->ip_addr,
                        FDFS_STORAGE_ID_MAX_SIZE);
                memcpy(pDestServer->ip_addr, conn->ip_addr,
                        IP_ADDRESS_SIZE);
                int2buff(conn->port, pDestServer->port);
            }
            pDestServer++;

            pClientInfo->chg_count.tracker_leader =
                tracker_leader_chg_count;
            p = (char *)pDestServer;
        }

        trunk_chg_count = pClientInfo->pGroup->trunk_chg_count;
        if (pClientInfo->pStorage->trunk_chg_count != trunk_chg_count)
        {
            *pFlags |= FDFS_CHANGE_FLAG_TRUNK_SERVER;

            pDestServer = (FDFSStorageBrief *)p;
            memset(p, 0, sizeof(FDFSStorageBrief));

            pServer = pClientInfo->pGroup->pTrunkServer;
            if (pServer != NULL)
            {
                pDestServer->status = pServer->status;
                memcpy(pDestServer->id, pServer->id,
                        FDFS_STORAGE_ID_MAX_SIZE);
                memcpy(pDestServer->ip_addr,
                        fdfs_get_ipaddr_by_peer_ip(&pServer->ip_addrs,
                            pTask->client_ip), IP_ADDRESS_SIZE);
                int2buff(pServer->storage_port, pDestServer->port);
            }
            pDestServer++;

            pClientInfo->pStorage->trunk_chg_count = trunk_chg_count;
            p = (char *)pDestServer;
        }

        group_chg_count = pClientInfo->pGroup->chg_count;
        if (pClientInfo->pStorage->chg_count != group_chg_count)
        {
            *pFlags |= FDFS_CHANGE_FLAG_GROUP_SERVER;

            pDestServer = (FDFSStorageBrief *)p;
            ppEnd = pClientInfo->pGroup->sorted_servers +
                pClientInfo->pGroup->storage_count;
            for (ppServer=pClientInfo->pGroup->sorted_servers;
                    ppServer<ppEnd; ppServer++, pDestServer++)
            {
                pDestServer->status = (*ppServer)->status;
                memcpy(pDestServer->id, (*ppServer)->id,
                        FDFS_STORAGE_ID_MAX_SIZE);
                memcpy(pDestServer->ip_addr,
                        fdfs_get_ipaddr_by_peer_ip(&(*ppServer)->ip_addrs,
                            pTask->client_ip), IP_ADDRESS_SIZE);
                int2buff((*ppServer)->storage_port, pDestServer->port);
                memcpy(pDestServer->sync_key, (*ppServer)->sync_key,
                        FDFS_STORAGE_SYNC_KEY_LEN);
            }

            pClientInfo->pStorage->chg_count = group_chg_count;
            p = (char *)pDestServer;
        }
    }

	pTask->send.ptr->length = p - pTask->send.ptr->data;
	return 0;
}

static int tracker_changelog_response(struct fast_task_info *pTask,
		FDFSStorageDetail *pStorage)
{
	char filename[MAX_PATH_SIZE];
	int64_t changelog_fsize;
	int read_bytes;
	int chg_len;
	int result;
	int fd;

	changelog_fsize = g_changelog_fsize;
	chg_len = changelog_fsize - pStorage->changelog_offset;
	if (chg_len < 0)
	{
		chg_len = 0;
	}

	if (chg_len == 0)
	{
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return 0;
	}

	if (chg_len > sizeof(TrackerHeader) + TRACKER_MAX_PACKAGE_SIZE)
	{
		chg_len = TRACKER_MAX_PACKAGE_SIZE - sizeof(TrackerHeader);
	}

    fc_get_one_subdir_full_filename(SF_G_BASE_PATH_STR, SF_G_BASE_PATH_LEN,
            "data", 4, STORAGE_SERVERS_CHANGELOG_FILENAME_STR,
            STORAGE_SERVERS_CHANGELOG_FILENAME_LEN, filename);
	fd = open(filename, O_RDONLY);
	if (fd < 0)
	{
		result = errno != 0 ? errno : EACCES;
		logError("file: "__FILE__", line: %d, " \
			"client ip: %s, open changelog file %s fail, " \
			"errno: %d, error info: %s", \
			__LINE__, pTask->client_ip, \
			filename, result, STRERROR(result));
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return result;
	}

	if (pStorage->changelog_offset > 0 && \
		lseek(fd, pStorage->changelog_offset, SEEK_SET) < 0)
	{
		result = errno != 0 ? errno : EIO;
		logError("file: "__FILE__", line: %d, " \
			"client ip: %s, lseek changelog file %s fail, "\
			"errno: %d, error info: %s", \
			__LINE__, pTask->client_ip, \
			filename, result, STRERROR(result));
		close(fd);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return result;
	}

	read_bytes = fc_safe_read(fd, pTask->send.ptr->data +
            sizeof(TrackerHeader), chg_len);
	close(fd);

	if (read_bytes != chg_len)
	{
		result = errno != 0 ? errno : EIO;
		logError("file: "__FILE__", line: %d, " \
			"client ip: %s, read changelog file %s fail, "\
			"errno: %d, error info: %s", \
			__LINE__, pTask->client_ip, \
			filename, result, STRERROR(result));

		close(fd);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return result;
	}

	pStorage->changelog_offset += chg_len;
	tracker_save_storages();

	pTask->send.ptr->length = sizeof(TrackerHeader) + chg_len;
	return 0;
}

static int tracker_deal_changelog_req(struct fast_task_info *pTask)
{
	int result;
	char group_name[FDFS_GROUP_NAME_MAX_LEN + 1];
	char *storage_id;
	FDFSGroupInfo *pGroup;
	FDFSStorageDetail *pStorage;
	TrackerClientInfo *pClientInfo;
	
	pClientInfo = (TrackerClientInfo *)pTask->arg;
	pStorage = NULL;

	do
	{
	if (pClientInfo->pGroup != NULL && pClientInfo->pStorage != NULL)
	{  //already logined
		if (pTask->recv.ptr->length - sizeof(TrackerHeader) != 0)
		{
			logError("file: "__FILE__", line: %d, " \
				"cmd=%d, client ip: %s, package size " \
				PKG_LEN_PRINTF_FORMAT" is not correct, " \
				"expect length = %d", __LINE__, \
				TRACKER_PROTO_CMD_STORAGE_CHANGELOG_REQ, \
				pTask->client_ip, pTask->recv.ptr->length - \
				(int)sizeof(TrackerHeader), 0);

			result = EINVAL;
			break;
		}

		pStorage = pClientInfo->pStorage;
		result = 0;
	}
	else
	{
		if (pTask->recv.ptr->length - sizeof(TrackerHeader) != \
			FDFS_GROUP_NAME_MAX_LEN + FDFS_STORAGE_ID_MAX_SIZE)
		{
			logError("file: "__FILE__", line: %d, " \
				"cmd=%d, client ip: %s, package size " \
				PKG_LEN_PRINTF_FORMAT" is not correct, " \
				"expect length = %d", __LINE__, \
				TRACKER_PROTO_CMD_STORAGE_CHANGELOG_REQ, \
				pTask->client_ip, pTask->recv.ptr->length - \
				(int)sizeof(TrackerHeader), \
				FDFS_GROUP_NAME_MAX_LEN + \
				FDFS_STORAGE_ID_MAX_SIZE);

			result = EINVAL;
			break;
		}

		memcpy(group_name, pTask->recv.ptr->data + sizeof(TrackerHeader),
			FDFS_GROUP_NAME_MAX_LEN);
		*(group_name + FDFS_GROUP_NAME_MAX_LEN) = '\0';
		pGroup = tracker_mem_get_group(group_name);
		if (pGroup == NULL)
		{
			logError("file: "__FILE__", line: %d, "
				"client ip: %s, group_name: %s not exist",
				__LINE__, pTask->client_ip, group_name);
			result = ENOENT;
			break;
		}

		storage_id = pTask->recv.ptr->data + sizeof(TrackerHeader) +
				FDFS_GROUP_NAME_MAX_LEN;
		*(storage_id + FDFS_STORAGE_ID_MAX_SIZE - 1) = '\0';
		pStorage = tracker_mem_get_storage(pGroup, storage_id);
		if (pStorage == NULL)
		{
			logError("file: "__FILE__", line: %d, " \
				"client ip: %s, group_name: %s, " \
				"storage server: %s not exist", \
				__LINE__, pTask->client_ip, \
				group_name, storage_id);
			result = ENOENT;
			break;
		}
		
		result = 0;
	}
	} while (0);

	if (result != 0)
	{
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return result;
	}

	return tracker_changelog_response(pTask, pStorage);
}

static int tracker_deal_get_trunk_fid(struct fast_task_info *pTask)
{
	TrackerClientInfo *pClientInfo;
	
	pClientInfo = (TrackerClientInfo *)pTask->arg;
	if (pTask->recv.ptr->length - sizeof(TrackerHeader) != 0)
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd=%d, client ip: %s, package size " \
			PKG_LEN_PRINTF_FORMAT" is not correct, " \
			"expect length = %d", __LINE__, \
			TRACKER_PROTO_CMD_STORAGE_FETCH_TRUNK_FID, \
			pTask->client_ip, pTask->recv.ptr->length - \
			(int)sizeof(TrackerHeader), 0);

		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	pTask->send.ptr->length = sizeof(TrackerHeader) + sizeof(int);
	int2buff(pClientInfo->pGroup->current_trunk_file_id,
		pTask->send.ptr->data + sizeof(TrackerHeader));

	return 0;
}

static int tracker_deal_parameter_req(struct fast_task_info *pTask)
{
	char reserved_space_str[32];
    int body_len;

	if (pTask->recv.ptr->length - sizeof(TrackerHeader) != 0)
	{
		logError("file: "__FILE__", line: %d, "
			"cmd=%d, client ip: %s, package size "
			PKG_LEN_PRINTF_FORMAT" is not correct, "
			"expect length = %d", __LINE__,
			TRACKER_PROTO_CMD_STORAGE_PARAMETER_REQ,
			pTask->client_ip, pTask->recv.ptr->length -
			(int)sizeof(TrackerHeader), 0);

		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}
	
    body_len = sprintf(pTask->send.ptr->data + sizeof(TrackerHeader),
            "use_storage_id=%d\n"
            "id_type_in_filename=%s\n"
            "trust_storage_server_id=%d\n"
            "response_ip_addr_size=%d\n"
            "storage_ip_changed_auto_adjust=%d\n"
            "storage_sync_file_max_delay=%d\n"
            "store_path=%d\n"
            "reserved_storage_space=%s\n"
            "use_trunk_file=%d\n"
            "slot_min_size=%d\n"
            "slot_max_size=%d\n"
            "trunk_alloc_alignment_size=%d\n"
            "trunk_file_size=%d\n"
            "trunk_create_file_advance=%d\n"
            "trunk_create_file_time_base=%02d:%02d\n"
            "trunk_create_file_interval=%d\n"
            "trunk_create_file_space_threshold=%"PRId64"\n"
            "trunk_init_check_occupying=%d\n"
            "trunk_init_reload_from_binlog=%d\n"
            "trunk_free_space_merge=%d\n"
            "delete_unused_trunk_files=%d\n"
            "trunk_compress_binlog_min_interval=%d\n"
            "trunk_compress_binlog_interval=%d\n"
            "trunk_compress_binlog_time_base=%02d:%02d\n"
            "trunk_binlog_max_backups=%d\n"
            "store_slave_file_use_link=%d\n",
        g_use_storage_id, g_id_type_in_filename ==
            FDFS_ID_TYPE_SERVER_ID ? "id" : "ip",
        g_trust_storage_server_id, g_response_ip_addr_size,
        g_storage_ip_changed_auto_adjust,
        g_storage_sync_file_max_delay, g_groups.store_path,
        fdfs_storage_reserved_space_to_string(
                &g_storage_reserved_space, reserved_space_str),
        g_if_use_trunk_file,
        g_slot_min_size, g_slot_max_size,
        g_trunk_alloc_alignment_size,
        g_trunk_file_size, g_trunk_create_file_advance,
        g_trunk_create_file_time_base.hour,
        g_trunk_create_file_time_base.minute,
        g_trunk_create_file_interval,
        g_trunk_create_file_space_threshold,
        g_trunk_init_check_occupying,
        g_trunk_init_reload_from_binlog,
        g_trunk_free_space_merge,
        g_delete_unused_trunk_files,
        g_trunk_compress_binlog_min_interval,
        g_trunk_compress_binlog_interval,
        g_trunk_compress_binlog_time_base.hour,
        g_trunk_compress_binlog_time_base.minute,
        g_trunk_binlog_max_backups,
        g_store_slave_file_use_link);

	pTask->send.ptr->length = sizeof(TrackerHeader) + body_len;
	return 0;
}

static int tracker_deal_storage_replica_chg(struct fast_task_info *pTask)
{
	int server_count;
	FDFSStorageBrief *briefServers;
	int nPkgLen;

	nPkgLen = pTask->recv.ptr->length - sizeof(TrackerHeader);
	if ((nPkgLen <= 0) || (nPkgLen % sizeof(FDFSStorageBrief) != 0))
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd=%d, client ip addr: %s, " \
			"package size %d is not correct", \
			__LINE__, TRACKER_PROTO_CMD_STORAGE_REPLICA_CHG, \
			pTask->client_ip, nPkgLen);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	server_count = nPkgLen / sizeof(FDFSStorageBrief);
	if (server_count > FDFS_MAX_SERVERS_EACH_GROUP)
	{
		logError("file: "__FILE__", line: %d, " \
			"client ip addr: %s, return storage count: %d" \
			" exceed max: %d", __LINE__, \
			pTask->client_ip, server_count, \
			FDFS_MAX_SERVERS_EACH_GROUP);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	pTask->send.ptr->length = sizeof(TrackerHeader);
    if (g_if_leader_self)
    {
        logDebug("file: "__FILE__", line: %d, " \
                "client ip addr: %s, ignore storage info sync, "
                "server_count: %d", __LINE__, pTask->client_ip, server_count);
        return 0;
    }
    else
    {
        briefServers = (FDFSStorageBrief *)(pTask->send.ptr->data +
                sizeof(TrackerHeader));
        return tracker_mem_sync_storages(((TrackerClientInfo *)pTask->arg)->
                pGroup, briefServers, server_count);
    }
}

static int tracker_deal_report_trunk_fid(struct fast_task_info *pTask)
{
	int current_trunk_fid;
	TrackerClientInfo *pClientInfo;
	
	pClientInfo = (TrackerClientInfo *)pTask->arg;

	if (pTask->recv.ptr->length - sizeof(TrackerHeader) != sizeof(int))
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd=%d, client ip addr: %s, " \
			"package size "PKG_LEN_PRINTF_FORMAT" " \
			"is not correct", __LINE__, \
			TRACKER_PROTO_CMD_STORAGE_REPORT_TRUNK_FID, \
			pTask->client_ip, pTask->recv.ptr->length - \
			(int)sizeof(TrackerHeader));
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	pTask->send.ptr->length = sizeof(TrackerHeader);
	current_trunk_fid = buff2int(pTask->recv.ptr->data + sizeof(TrackerHeader));
	if (current_trunk_fid < 0)
	{
		logError("file: "__FILE__", line: %d, " \
			"client ip: %s, invalid current trunk file id: %d", \
			__LINE__, pTask->client_ip, current_trunk_fid);
		return EINVAL;
	}

	if (pClientInfo->pStorage != pClientInfo->pGroup->pTrunkServer)
	{
		logError("file: "__FILE__", line: %d, " \
			"client ip: %s, i am not the trunk server", \
			__LINE__, pTask->client_ip);
		return EINVAL;
	}

	if (pClientInfo->pGroup->current_trunk_file_id < current_trunk_fid)
	{
		pClientInfo->pGroup->current_trunk_file_id = current_trunk_fid;
		return tracker_save_groups();
	}
	else
	{
		return 0;
	}
}

static int tracker_deal_report_trunk_free_space(struct fast_task_info *pTask)
{
	int64_t trunk_free_space;
	TrackerClientInfo *pClientInfo;
	
	pClientInfo = (TrackerClientInfo *)pTask->arg;
	if (pTask->recv.ptr->length - sizeof(TrackerHeader) != 8)
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd=%d, client ip addr: %s, " \
			"package size "PKG_LEN_PRINTF_FORMAT" " \
			"is not correct", __LINE__, \
			TRACKER_PROTO_CMD_STORAGE_REPORT_TRUNK_FREE, \
			pTask->client_ip, pTask->recv.ptr->length - \
			(int)sizeof(TrackerHeader));
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	pTask->send.ptr->length = sizeof(TrackerHeader);
	trunk_free_space = buff2long(pTask->recv.ptr->data + sizeof(TrackerHeader));
	if (trunk_free_space < 0)
	{
		logError("file: "__FILE__", line: %d, " \
			"client ip: %s, invalid trunk free space: " \
			"%"PRId64, __LINE__, pTask->client_ip, \
			trunk_free_space);
		return EINVAL;
	}

	if (pClientInfo->pStorage != pClientInfo->pGroup->pTrunkServer)
	{
		logError("file: "__FILE__", line: %d, " \
			"client ip: %s, i am not the trunk server", \
			__LINE__, pTask->client_ip);
		return EINVAL;
	}

	pClientInfo->pGroup->trunk_free_mb = trunk_free_space;
	tracker_find_max_free_space_group();
	return 0;
}

static int get_tracker_server_index(const char *ip_addr, const int port)
{
    TrackerClusterServer **ppServer;
    TrackerClusterServer **ppEnd;

    if (g_tracker_servers.server_count == 0)
    {
        return -1;
    }

    ppEnd = g_tracker_servers.servers + g_tracker_servers.server_count;
    for (ppServer=g_tracker_servers.servers; ppServer<ppEnd; ppServer++)
    {
        if (fdfs_server_contain(&(*ppServer)->server, ip_addr, port))
        {
            return ppServer - g_tracker_servers.servers;
        }
    }

    return -1;
}

static int tracker_parse_notified_leader(struct fast_task_info *pTask,
        const char cmd, ConnectionInfo *leader, int *server_index)
{
    char *pServerPort;
    char *pLeaderIpAndPort;
    char *ipAndPort[2];
    char formatted_ip[FORMATTED_IP_SIZE];
    int server_port;

    if (pTask->recv.ptr->length - sizeof(TrackerHeader) >
            8 + FDFS_MAX_IP_PORT_SIZE)
    {
        logError("file: "__FILE__", line: %d, "
                "cmd=%d, client ip addr: %s, "
                "package size "PKG_LEN_PRINTF_FORMAT" "
                "is too large, exceeds max length: %d", __LINE__,
                cmd, pTask->client_ip, pTask->recv.ptr->length -
                (int)sizeof(TrackerHeader), 8 + FDFS_MAX_IP_PORT_SIZE);
        return EINVAL;
    }

    *(pTask->recv.ptr->data + pTask->recv.ptr->length) = '\0';
    pServerPort = pTask->recv.ptr->data + sizeof(TrackerHeader);
    server_port = buff2long(pServerPort);
    if (get_tracker_server_index(pTask->client_ip, server_port) < 0)
    {
        format_ip_address(pTask->client_ip, formatted_ip);
        logError("file: "__FILE__", line: %d, "
                "tracker %s:%u not exist!", __LINE__,
                formatted_ip, server_port);
        return EACCES;
    }

    pLeaderIpAndPort = pServerPort + 8;
    if (parseAddress(pLeaderIpAndPort, ipAndPort) != 2)
    {
        logError("file: "__FILE__", line: %d, "
                "client ip: %s, invalid ip and port: %s",
                __LINE__, pTask->client_ip, pLeaderIpAndPort);
        return EINVAL;
    }

    fc_safe_strcpy(leader->ip_addr, ipAndPort[0]);
    leader->port = atoi(ipAndPort[1]);
    *server_index = get_tracker_server_index(
            leader->ip_addr, leader->port);
    if (*server_index < 0)
    {
        format_ip_address(leader->ip_addr, formatted_ip);
        logError("file: "__FILE__", line: %d, "
                "client ip: %s, leader %s:%u not exist",
                __LINE__, pTask->client_ip,
                formatted_ip, leader->port);
        return ENOENT;
    }

    return 0;
}

static int tracker_deal_notify_next_leader(struct fast_task_info *pTask)
{
    ConnectionInfo leader;
    char formatted_ip[FORMATTED_IP_SIZE];
    int server_index = -1;
    int result;

    if ((result=tracker_parse_notified_leader(pTask,
                    TRACKER_PROTO_CMD_TRACKER_NOTIFY_NEXT_LEADER,
                    &leader, &server_index)) != 0)
    {
        pTask->send.ptr->length = sizeof(TrackerHeader);
        return EINVAL;
    }

    pTask->send.ptr->length = sizeof(TrackerHeader);
	if (g_if_leader_self && !(leader.port == SF_G_INNER_PORT &&
		is_local_host_ip(leader.ip_addr)))
    {
        g_if_leader_self = false;
        g_tracker_servers.leader = NULL;
        g_tracker_leader_chg_count++;

        format_ip_address(leader.ip_addr, formatted_ip);
        logError("file: "__FILE__", line: %d, "
                "client ip: %s, two leaders occur, new leader "
                "is %s:%u", __LINE__, pTask->client_ip,
                formatted_ip, leader.port);
        return EINVAL;
    }

	g_next_leader_index = server_index;
	return 0;
}

static int tracker_deal_commit_next_leader(struct fast_task_info *pTask)
{
    ConnectionInfo leader;
    char formatted_ip[FORMATTED_IP_SIZE];
    int server_index;
    bool leader_self;
    int result;

    if ((result=tracker_parse_notified_leader(pTask,
                    TRACKER_PROTO_CMD_TRACKER_COMMIT_NEXT_LEADER,
                    &leader, &server_index)) != 0)
    {
        pTask->send.ptr->length = sizeof(TrackerHeader);
        return EINVAL;
    }

	pTask->send.ptr->length = sizeof(TrackerHeader);
	if (server_index != g_next_leader_index)
	{
        format_ip_address(leader.ip_addr, formatted_ip);
		logError("file: "__FILE__", line: %d, "
			"client ip: %s, can't commit leader %s:%u",
			__LINE__, pTask->client_ip,
			formatted_ip, leader.port);
		return EINVAL;
	}

    leader_self = (leader.port == SF_G_INNER_PORT) &&
            is_local_host_ip(leader.ip_addr);
    relationship_set_tracker_leader(server_index, &leader, leader_self);

	return 0;
}

static int tracker_deal_server_get_storage_status(struct fast_task_info *pTask)
{
	char group_name[FDFS_GROUP_NAME_MAX_LEN + 1];
	char *ip_port;
	FDFSGroupInfo *pGroup;
	FDFSStorageDetail *pStorage;
	FDFSStorageBrief *pDest;
    char *parts[2];
    char *ip_addr;
    int port;
	int nPkgLen;

	nPkgLen = pTask->recv.ptr->length - sizeof(TrackerHeader);
	if (nPkgLen <= FDFS_GROUP_NAME_MAX_LEN || nPkgLen >
            FDFS_GROUP_NAME_MAX_LEN + FDFS_MAX_IP_PORT_SIZE)
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd=%d, client ip addr: %s, " \
			"package size %d is not correct", __LINE__, \
			TRACKER_PROTO_CMD_STORAGE_GET_STATUS, \
			pTask->client_ip, nPkgLen);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	memcpy(group_name, pTask->recv.ptr->data + sizeof(TrackerHeader),
			FDFS_GROUP_NAME_MAX_LEN);
	*(group_name + FDFS_GROUP_NAME_MAX_LEN) = '\0';
	pGroup = tracker_mem_get_group(group_name);
	if (pGroup == NULL)
	{
		logError("file: "__FILE__", line: %d, " \
			"client ip: %s, invalid group_name: %s", \
			__LINE__, pTask->client_ip, group_name);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return ENOENT;
	}

    *(pTask->recv.ptr->data + pTask->recv.ptr->length) = '\0';
    ip_port = pTask->recv.ptr->data + sizeof(TrackerHeader) +
        FDFS_GROUP_NAME_MAX_LEN;
    if (parseAddress(ip_port, parts) != 2)
    {
        logError("file: "__FILE__", line: %d, "
                "client ip: %s, invalid ip port: %s",
                __LINE__, pTask->client_ip, ip_port);
        pTask->send.ptr->length = sizeof(TrackerHeader);
        return EINVAL;
    }

    ip_addr = parts[0];
    port = atoi(parts[1]);
	pStorage = tracker_mem_get_storage_by_ip_port(pGroup, ip_addr, port);
	if (pStorage == NULL)
    {
        logError("file: "__FILE__", line: %d, "
                "client ip: %s, group_name: %s, ip_addr: %s, "
                "port: %d, storage server not exist", __LINE__,
                pTask->client_ip, group_name, ip_addr, port);
        pTask->send.ptr->length = sizeof(TrackerHeader);
        return ENOENT;
    }

	pTask->send.ptr->length = sizeof(TrackerHeader) + sizeof(FDFSStorageBrief);
	pDest = (FDFSStorageBrief *)(pTask->send.ptr->data + sizeof(TrackerHeader));
	memset(pDest, 0, sizeof(FDFSStorageBrief));
	strcpy(pDest->id, pStorage->id);
	strcpy(pDest->ip_addr, pStorage->ip_addrs.ips[0].address);
	pDest->status = pStorage->status;
	int2buff(pStorage->storage_port, pDest->port);

	return 0;
}

static int tracker_deal_get_storage_id(struct fast_task_info *pTask)
{
	char group_name[FDFS_GROUP_NAME_MAX_LEN + 1];
	char *ip_port;
	FDFSStorageIdInfo *pFDFSStorageIdInfo;
    FDFSStorageId storage_id;
    char *parts[2];
    char *ip_addr;
    int port;
	int nPkgLen;
	int id_len;

	nPkgLen = pTask->recv.ptr->length - sizeof(TrackerHeader);
	if (nPkgLen <= FDFS_GROUP_NAME_MAX_LEN || nPkgLen >
            FDFS_GROUP_NAME_MAX_LEN + FDFS_MAX_IP_PORT_SIZE)
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd=%d, client ip addr: %s, " \
			"package size %d is not correct", __LINE__, \
			TRACKER_PROTO_CMD_STORAGE_GET_SERVER_ID, \
			pTask->client_ip, nPkgLen);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	memcpy(group_name, pTask->recv.ptr->data + sizeof(TrackerHeader),
			FDFS_GROUP_NAME_MAX_LEN);
	*(group_name + FDFS_GROUP_NAME_MAX_LEN) = '\0';

    *(pTask->recv.ptr->data + pTask->recv.ptr->length) = '\0';
    ip_port = pTask->recv.ptr->data + sizeof(TrackerHeader) +
        FDFS_GROUP_NAME_MAX_LEN;
    if (parseAddress(ip_port, parts) != 2)
    {
        logError("file: "__FILE__", line: %d, "
                "client ip: %s, invalid ip port: %s",
                __LINE__, pTask->client_ip, ip_port);
        pTask->send.ptr->length = sizeof(TrackerHeader);
        return EINVAL;
    }

    ip_addr = parts[0];
    port = atoi(parts[1]);
	if (g_use_storage_id)
	{
		pFDFSStorageIdInfo = fdfs_get_storage_id_by_group_and_ip_port(
                group_name, ip_addr, port);
		if (pFDFSStorageIdInfo == NULL)
		{
			logError("file: "__FILE__", line: %d, "
				"cmd=%d, client ip addr: %s, "
				"group_name: %s, storage ip: %s, port: %d not exist",
				__LINE__, TRACKER_PROTO_CMD_STORAGE_GET_SERVER_ID,
				pTask->client_ip, group_name, ip_addr, port);
			pTask->send.ptr->length = sizeof(TrackerHeader);
			return ENOENT;
		}

		storage_id.ptr = pFDFSStorageIdInfo->id;
	}
	else
    {
        // 当IP地址为IPv6时，其storage_id值为IP地址的short code
        if (is_ipv6_addr(ip_addr))
        {
            storage_id.ptr = fdfs_ip_to_shortcode(ip_addr,
                    storage_id.holder);
        }
        else
        {
            storage_id.ptr = ip_addr;
        }
    }

	id_len = strlen(storage_id.ptr);
	pTask->send.ptr->length = sizeof(TrackerHeader) + id_len; 
	memcpy(pTask->send.ptr->data + sizeof(TrackerHeader),
            storage_id.ptr, id_len);
	return 0;
}

static int tracker_deal_get_my_ip(struct fast_task_info *pTask)
{
	int nPkgLen;
    int body_len;

	nPkgLen = pTask->recv.ptr->length - sizeof(TrackerHeader);
	if (nPkgLen != sizeof(FDFSGetMyIPReqBody))
    {
        logError("file: "__FILE__", line: %d, "
                "cmd=%d, client ip addr: %s, package size %d "
                "is not correct, expect length: %d", __LINE__,
                TRACKER_PROTO_CMD_STORAGE_GET_MY_IP,
                pTask->client_ip, nPkgLen,
                (int)sizeof(FDFSGetMyIPReqBody));
        pTask->send.ptr->length = sizeof(TrackerHeader);
        return EINVAL;
    }

    if (g_use_storage_id)
	{
        FDFSGetMyIPReqBody *req;
        FDFSStorageIdInfo *pFDFSStorageIdInfo;
        int port;

        req = (FDFSGetMyIPReqBody *)(pTask->recv.ptr->
                data + sizeof(TrackerHeader));
        *(req->group_name + FDFS_GROUP_NAME_MAX_LEN) = '\0';
        port = buff2int(req->port);
		pFDFSStorageIdInfo = fdfs_get_storage_id_by_group_and_ip_port(
                req->group_name, pTask->client_ip, port);
		if (pFDFSStorageIdInfo == NULL)
		{
			logWarning("file: "__FILE__", line: %d, "
				"cmd=%d, client ip addr: %s, port: %d, "
				"group_name: %s, storage ip not exist "
                "in storage_ids.conf", __LINE__,
                TRACKER_PROTO_CMD_STORAGE_GET_MY_IP,
				pTask->client_ip, port, req->group_name);

            body_len = strlen(pTask->client_ip);
            memcpy(pTask->send.ptr->data + sizeof(TrackerHeader),
                    pTask->client_ip, body_len);
		}
        else
        {
            body_len = fdfs_multi_ips_to_string(
                    &pFDFSStorageIdInfo->ip_addrs,
                    pTask->send.ptr->data + sizeof(TrackerHeader),
                    pTask->send.ptr->size - sizeof(TrackerHeader));
        }
	}
	else
	{
        body_len = strlen(pTask->client_ip);
        memcpy(pTask->send.ptr->data + sizeof(TrackerHeader),
                pTask->client_ip, body_len);
	}

	pTask->send.ptr->length = sizeof(TrackerHeader) + body_len;
    return 0;
}

static int tracker_deal_get_storage_group_name(struct fast_task_info *pTask)
{
	char ip_addr[IP_ADDRESS_SIZE];
    char formatted_ip[FORMATTED_IP_SIZE];
	FDFSStorageIdInfo *pFDFSStorageIdInfo;
    char *pPort;
    int port;
	int nPkgLen;

	if (!g_use_storage_id)
	{
		logError("file: "__FILE__", line: %d, "
                "use_storage_id is disabled, can't get group name "
                "from storage ip and port!", __LINE__);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EOPNOTSUPP;
    }

	nPkgLen = pTask->recv.ptr->length - sizeof(TrackerHeader);
	if (nPkgLen < 4)
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd=%d, client ip addr: %s, " \
			"package size %d is not correct", __LINE__, \
			TRACKER_PROTO_CMD_STORAGE_GET_GROUP_NAME, \
			pTask->client_ip, nPkgLen);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	if (nPkgLen == 4)  //port only
	{
		strcpy(ip_addr, pTask->client_ip);
        pPort = pTask->recv.ptr->data + sizeof(TrackerHeader);
	}
	else  //ip_addr and port
	{
		int ip_len;

		ip_len = nPkgLen - 4;
		if (ip_len >= IP_ADDRESS_SIZE)
		{
            logError("file: "__FILE__", line: %d, " \
                    "ip address is too long, length: %d",
                    __LINE__, ip_len);
            pTask->send.ptr->length = sizeof(TrackerHeader);
            return ENAMETOOLONG;
		}

		memcpy(ip_addr, pTask->recv.ptr->data + sizeof(TrackerHeader), ip_len);
		*(ip_addr + ip_len) = '\0';
        pPort = pTask->recv.ptr->data + sizeof(TrackerHeader) + ip_len;
	}
    port = buff2int(pPort);

    pFDFSStorageIdInfo = fdfs_get_storage_id_by_ip_port(ip_addr, port);
    if (pFDFSStorageIdInfo == NULL)
    {
        format_ip_address(ip_addr, formatted_ip);
        logError("file: "__FILE__", line: %d, "
                "client ip: %s, can't get group name for storage %s:%u",
                __LINE__, pTask->client_ip, formatted_ip, port);
        pTask->send.ptr->length = sizeof(TrackerHeader);
        return ENOENT;
    }

	pTask->send.ptr->length = sizeof(TrackerHeader) + FDFS_GROUP_NAME_MAX_LEN;
    memset(pTask->send.ptr->data + sizeof(TrackerHeader),
            0, FDFS_GROUP_NAME_MAX_LEN);
	strcpy(pTask->send.ptr->data + sizeof(TrackerHeader),
            pFDFSStorageIdInfo->group_name);
	return 0;
}

static int tracker_deal_fetch_storage_ids(struct fast_task_info *pTask)
{
    FDFSFetchStorageIdsBody *req_body;
	FDFSStorageIdInfo *pIdsStart;
	FDFSStorageIdInfo *pIdsEnd;
	FDFSStorageIdInfo *pIdInfo;
	char *p;
	int *pCurrentCount;
    const char *rw_caption;
	int nPkgLen;
	int start_index;
    int group_len;
    int id_len;
    int ip_len;
    int caption_len;
    bool is_ipv6;
    char ip_str[256];

	nPkgLen = pTask->recv.ptr->length - sizeof(TrackerHeader);
	if (nPkgLen != sizeof(*req_body))
	{
		logError("file: "__FILE__", line: %d, "
			"cmd=%d, client ip addr: %s, package size %d "
            "is not correct, expect %d bytes", __LINE__,
			TRACKER_PROTO_CMD_STORAGE_FETCH_STORAGE_IDS,
			pTask->client_ip, nPkgLen, (int)sizeof(*req_body));
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

    req_body = (FDFSFetchStorageIdsBody *)(pTask->recv.ptr->data +
            sizeof(TrackerHeader));
    if (!g_use_storage_id)
	{
        if (req_body->allow_empty)
        {
            pTask->send.ptr->length = sizeof(TrackerHeader) + 8;
            memset(pTask->send.ptr->data + sizeof(TrackerHeader), 0, 8);
            return 0;
        }

		logError("file: "__FILE__", line: %d, "
			"client ip addr: %s, operation not supported",
			__LINE__, pTask->client_ip);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EOPNOTSUPP;
	}

	start_index = buff2int(req_body->start_index);
	if (start_index < 0 || start_index >= g_storage_ids_by_id.count)
    {
        logError("file: "__FILE__", line: %d, "
                "client ip addr: %s, invalid offset: %d",
                __LINE__, pTask->client_ip, start_index);
        pTask->send.ptr->length = sizeof(TrackerHeader);
        return EINVAL;
    }

	p = pTask->send.ptr->data + sizeof(TrackerHeader);
	int2buff(g_storage_ids_by_id.count, p);
	p += sizeof(int);
	pCurrentCount = (int *)p;
	p += sizeof(int);

	pIdsStart = g_storage_ids_by_id.ids + start_index;
	pIdsEnd = g_storage_ids_by_id.ids + g_storage_ids_by_id.count;
	for (pIdInfo = pIdsStart; pIdInfo < pIdsEnd; pIdInfo++)
	{
		if ((int)(p - pTask->send.ptr->data) > pTask->send.ptr->size - 128)
		{
			break;
		}

        fdfs_multi_ips_to_string(&pIdInfo->ip_addrs,
                ip_str, sizeof(ip_str));
        is_ipv6 = is_ipv6_addr(ip_str);
        id_len = strlen(pIdInfo->id);
        group_len = strlen(pIdInfo->group_name);
        ip_len = strlen(ip_str);

        memcpy(p, pIdInfo->id, id_len);
        p += id_len;
        *p++ = ' ';

        memcpy(p, pIdInfo->group_name, group_len);
        p += group_len;
        *p++ = ' ';

        if (is_ipv6)
        {
            *p++ = '[';
        }
        memcpy(p, ip_str, ip_len);
        p += ip_len;
        if (is_ipv6)
        {
            *p++ = ']';
        }

        if (pIdInfo->port > 0)
        {
            *p++ = ':';
            p += fc_itoa(pIdInfo->port, p);
        }

        if (pIdInfo->rw_mode != fdfs_rw_both)
        {
            rw_caption = fdfs_get_storage_rw_caption(pIdInfo->rw_mode);
            caption_len = strlen(rw_caption);
            *p++ = ' ';
            memcpy(p, STORAGE_RW_OPTION_TAG_STR, STORAGE_RW_OPTION_TAG_LEN);
            p += STORAGE_RW_OPTION_TAG_LEN;
            memcpy(p, rw_caption, caption_len);
            p += caption_len;
        }

        *p++ = '\n';
	}

	int2buff((int)(pIdInfo - pIdsStart), (char *)pCurrentCount);
	pTask->send.ptr->length = p - pTask->send.ptr->data;

	return 0;
}

static int tracker_check_storage_identification(
        struct fast_task_info *pTask, const byte cmd,
        StorageIdentification *storage, FDFSGroupInfo **ppGroup)
{
    int port;

    *(storage->group_name + FDFS_GROUP_NAME_MAX_LEN) = '\0';
    *ppGroup = tracker_mem_get_group(storage->group_name);
    if (*ppGroup == NULL)
    {
        logError("file: "__FILE__", line: %d, cmd: %d, "
                "client ip: %s, invalid group_name: %s", __LINE__,
                cmd, pTask->client_ip, storage->group_name);
        return ENOENT;
    }
    *(storage->id + FDFS_STORAGE_ID_MAX_SIZE - 1) = '\0';
    port = buff2int(storage->port);
    return tracker_mem_check_storage_server(*ppGroup,
            pTask->client_ip, port, storage->id);
}

static int tracker_deal_storage_report_status(struct fast_task_info *pTask)
{
    StorageReportStatusBody *req;
    FDFSGroupInfo *pGroup;
    int result;

    if (pTask->recv.ptr->length - sizeof(TrackerHeader) != sizeof(*req))
    {
        logError("file: "__FILE__", line: %d, "
                "cmd=%d, client ip addr: %s, "
                "package size "PKG_LEN_PRINTF_FORMAT" "
                "is not correct, expected: %d", __LINE__,
                TRACKER_PROTO_CMD_STORAGE_REPORT_STATUS,
                pTask->client_ip, pTask->recv.ptr->length -
                (int)sizeof(TrackerHeader), (int)sizeof(*req));
        pTask->send.ptr->length = sizeof(TrackerHeader);
        return EINVAL;
    }

    pTask->send.ptr->length = sizeof(TrackerHeader);
    req = (StorageReportStatusBody *)(pTask->recv.
            ptr->data + sizeof(TrackerHeader));
    if ((result=tracker_check_storage_identification(pTask,
                    TRACKER_PROTO_CMD_STORAGE_REPORT_STATUS,
                    &req->storage, &pGroup)) != 0)
    {
        return result;
    }

    return tracker_mem_sync_storages(pGroup, &req->brief, 1);
}

static int tracker_deal_storage_change_status(struct fast_task_info *pTask)
{
	TrackerClientInfo *pClientInfo;
    int old_status;
    int new_status;

	if (pTask->recv.ptr->length - sizeof(TrackerHeader) != 1)
	{
		logError("file: "__FILE__", line: %d, "
			"cmd=%d, client ip addr: %s, "
			"body size "PKG_LEN_PRINTF_FORMAT" "
			"is not correct", __LINE__,
			TRACKER_PROTO_CMD_STORAGE_CHANGE_STATUS,
			pTask->client_ip, pTask->recv.ptr->length -
			(int)sizeof(TrackerHeader));
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	pClientInfo = (TrackerClientInfo *)pTask->arg;
    old_status = pClientInfo->pStorage->status;
	pTask->send.ptr->length = sizeof(TrackerHeader);

    new_status = *(pTask->recv.ptr->data + sizeof(TrackerHeader));
    if ((old_status == new_status) ||
            (FDFS_IS_AVAILABLE_STATUS(old_status) &&
             FDFS_IS_AVAILABLE_STATUS(new_status)))
    {
        logInfo("file: "__FILE__", line: %d, "
                "client ip: %s, do NOT change storage status, "
                "old status: %d (%s), new status: %d (%s)",
                __LINE__, pTask->client_ip,
                old_status, get_storage_status_caption(old_status),
                new_status, get_storage_status_caption(new_status));
        return 0;
    }
    if (new_status == FDFS_STORAGE_STATUS_ONLINE  ||
            new_status == FDFS_STORAGE_STATUS_ACTIVE)
    {
        new_status = FDFS_STORAGE_STATUS_OFFLINE;
    }

    pClientInfo->pStorage->status = new_status;
	tracker_save_storages();

    logInfo("file: "__FILE__", line: %d, "
            "client ip: %s, set storage status from %d (%s) "
            "to %d (%s)", __LINE__, pTask->client_ip,
            old_status, get_storage_status_caption(old_status),
            new_status, get_storage_status_caption(new_status));
	return 0;
}

static int tracker_deal_storage_fetch_sync_key(struct fast_task_info *pTask)
{
	StorageFetchSyncKeyBody *req;
	FDFSGroupInfo *pGroup;
    FDFSStorageDetail *pSrcStorage;
	int result;

	if (pTask->recv.ptr->length - sizeof(TrackerHeader) !=
			sizeof(StorageFetchSyncKeyBody))
    {
        logError("file: "__FILE__", line: %d, "
                "cmd: %d, client ip: %s, "
                "package size "PKG_LEN_PRINTF_FORMAT" "
                "is not correct, expect length: %d",
                __LINE__, TRACKER_PROTO_CMD_STORAGE_FETCH_SYNC_KEY,
                pTask->client_ip, pTask->recv.ptr->length -
                (int)sizeof(TrackerHeader),
                (int)sizeof(StorageFetchSyncKeyBody));
        pTask->send.ptr->length = sizeof(TrackerHeader);
        return EINVAL;
    }

	req = (StorageFetchSyncKeyBody *)(pTask->recv.ptr->data +
            sizeof(TrackerHeader));
    if ((result=tracker_check_storage_identification(pTask,
                    TRACKER_PROTO_CMD_STORAGE_FETCH_SYNC_KEY,
                    &req->storage, &pGroup)) != 0)
    {
        pTask->send.ptr->length = sizeof(TrackerHeader);
        return result;
    }

    *(req->src_storage_id + FDFS_STORAGE_ID_MAX_SIZE - 1) = '\0';
    if ((pSrcStorage=tracker_mem_get_storage(pGroup,
                req->src_storage_id)) == NULL)
    {
        logError("file: "__FILE__", line: %d, "
                "client ip: %s, src storage: %s not exists",
                __LINE__, pTask->client_ip, req->src_storage_id);
        pTask->send.ptr->length = sizeof(TrackerHeader);
        return ENOENT;
    }

    memcpy(pTask->send.ptr->data + sizeof(TrackerHeader),
            pSrcStorage->sync_key, FDFS_STORAGE_SYNC_KEY_LEN);
    pTask->send.ptr->length = sizeof(TrackerHeader) +
        FDFS_STORAGE_SYNC_KEY_LEN;
	return 0;
}

static int tracker_deal_storage_join(struct fast_task_info *pTask)
{
	TrackerStorageJoinBodyResp *pJoinBodyResp;
	TrackerStorageJoinBody *pBody;
	TrackerServerInfo *pTrackerServer;
	TrackerServerInfo *pTrackerEnd;
	char *p;
	char *line_end;
	FDFSStorageJoinBody joinBody;
	int result;
	TrackerClientInfo *pClientInfo;
	char tracker_ip[IP_ADDRESS_SIZE];

	pClientInfo = (TrackerClientInfo *)pTask->arg;
	if (pTask->recv.ptr->length - sizeof(TrackerHeader) <
			sizeof(TrackerStorageJoinBody))
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd: %d, client ip: %s, " \
			"package size "PKG_LEN_PRINTF_FORMAT" " \
			"is not correct, expect length >= %d.", \
			__LINE__, TRACKER_PROTO_CMD_STORAGE_JOIN, \
			pTask->client_ip, pTask->recv.ptr->length - \
			(int)sizeof(TrackerHeader),
			(int)sizeof(TrackerStorageJoinBody));
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	pBody = (TrackerStorageJoinBody *)(pTask->recv.ptr->data +
            sizeof(TrackerHeader));
	joinBody.tracker_count = buff2long(pBody->tracker_count);
	if (joinBody.tracker_count <= 0 || \
		joinBody.tracker_count > FDFS_MAX_TRACKERS)
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd: %d, client ip: %s, " \
			"tracker_count: %d is invalid, it <= 0 or > %d", \
			__LINE__, TRACKER_PROTO_CMD_STORAGE_JOIN, \
			pTask->client_ip, joinBody.tracker_count, \
			FDFS_MAX_TRACKERS);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

    if (pTask->recv.ptr->length - sizeof(TrackerHeader) >
            sizeof(TrackerStorageJoinBody) + joinBody.tracker_count *
            FDFS_MAX_MULTI_IP_PORT_SIZE)
    {
        logError("file: "__FILE__", line: %d, "
                "cmd: %d, client ip: %s, "
                "package size "PKG_LEN_PRINTF_FORMAT" "
                "is too large, exceeds max length %d.",
                __LINE__, TRACKER_PROTO_CMD_STORAGE_JOIN,
                pTask->client_ip, pTask->recv.ptr->length -
                (int)sizeof(TrackerHeader),
                (int)sizeof(TrackerStorageJoinBody) +
                joinBody.tracker_count * FDFS_MAX_MULTI_IP_PORT_SIZE);
        pTask->send.ptr->length = sizeof(TrackerHeader);
        return EINVAL;
    }

	memcpy(joinBody.group_name, pBody->group_name, FDFS_GROUP_NAME_MAX_LEN);
	joinBody.group_name[FDFS_GROUP_NAME_MAX_LEN] = '\0';
	if ((result=fdfs_validate_group_name(joinBody.group_name)) != 0)
	{
		logError("file: "__FILE__", line: %d, " \
			"client ip: %s, invalid group_name: %s", \
			__LINE__, pTask->client_ip, \
			joinBody.group_name);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return result;
	}

	joinBody.storage_port = (int)buff2long(pBody->storage_port);
	if (joinBody.storage_port <= 0)
	{
		logError("file: "__FILE__", line: %d, " \
			"client ip: %s, invalid port: %d", \
			__LINE__, pTask->client_ip, \
			joinBody.storage_port);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	joinBody.store_path_count = (int)buff2long(pBody->store_path_count);
	if (joinBody.store_path_count <= 0 || joinBody.store_path_count > 256)
	{
		logError("file: "__FILE__", line: %d, " \
			"client ip: %s, invalid store_path_count: %d", \
			__LINE__, pTask->client_ip, \
			joinBody.store_path_count);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	joinBody.subdir_count_per_path = (int)buff2long(
					pBody->subdir_count_per_path);
	if (joinBody.subdir_count_per_path <= 0 ||
	    joinBody.subdir_count_per_path > 256)
	{
		logError("file: "__FILE__", line: %d, " \
			"client ip: %s, invalid subdir_count_per_path: %d", \
			__LINE__, pTask->client_ip, \
			joinBody.subdir_count_per_path);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

    *(pTask->recv.ptr->data + pTask->recv.ptr->length) = '\0';
    p = pTask->recv.ptr->data + sizeof(TrackerHeader) +
        sizeof(TrackerStorageJoinBody);
	pTrackerEnd = joinBody.tracker_servers + joinBody.tracker_count;
	for (pTrackerServer=joinBody.tracker_servers;
		pTrackerServer<pTrackerEnd; pTrackerServer++)
    {
        line_end = strchr(p, '\n');
        if (line_end == NULL)
        {
            logError("file: "__FILE__", line: %d, "
                    "client ip: %s, expect new line char!",
                    __LINE__, pTask->client_ip);
            pTask->send.ptr->length = sizeof(TrackerHeader);
            return EINVAL;
        }
        *line_end = '\0';
        if ((result=fdfs_parse_server_info_ex(p, FDFS_TRACKER_SERVER_DEF_PORT,
                        pTrackerServer, false)) != 0)
        {
            pTask->send.ptr->length = sizeof(TrackerHeader);
            return result;
        }

        p = line_end + 1;
    }

	joinBody.upload_priority = (int)buff2long(pBody->upload_priority);
	joinBody.join_time = (time_t)buff2long(pBody->join_time);
	joinBody.up_time = (time_t)buff2long(pBody->up_time);

	memcpy(joinBody.version, pBody->version, FDFS_VERSION_SIZE);
	*(joinBody.version + FDFS_VERSION_SIZE) = '\0';
	joinBody.init_flag = pBody->init_flag;
	joinBody.status = pBody->status;
	memcpy(joinBody.storage_id, pBody->storage_id, FDFS_STORAGE_ID_MAX_SIZE);
    memcpy(joinBody.sync_key, pBody->sync_key, FDFS_STORAGE_SYNC_KEY_LEN);
    pBody->current_tracker_ip[IP_ADDRESS_SIZE - 1] = '\0';

	getSockIpaddr(pTask->event.fd,
		tracker_ip, IP_ADDRESS_SIZE);
	insert_into_local_host_ip(tracker_ip);

    if (strcmp(tracker_ip, pBody->current_tracker_ip) != 0)
    {
		logInfo("file: "__FILE__", line: %d, "
                "storage ip: %s, tracker ip by socket: %s, "
                "tracker ip by report: %s", __LINE__, pTask->client_ip,
                tracker_ip, pBody->current_tracker_ip);
        insert_into_local_host_ip(pBody->current_tracker_ip);
    }

    result = tracker_mem_add_group_and_storage(pClientInfo,
            pTask->client_ip, &joinBody, true);
	if (result != 0)
	{
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return result;
	}

	pJoinBodyResp = (TrackerStorageJoinBodyResp *)(pTask->
            send.ptr->data + sizeof(TrackerHeader));
	memset(pJoinBodyResp, 0, sizeof(TrackerStorageJoinBodyResp));

    pJoinBodyResp->my_status = pClientInfo->pStorage->status;
	if (pClientInfo->pStorage->psync_src_server != NULL)
    {
        strcpy(pJoinBodyResp->src_id, pClientInfo->
                pStorage->psync_src_server->id);
    }

	pTask->send.ptr->length = sizeof(TrackerHeader) +
			sizeof(TrackerStorageJoinBodyResp);
	return 0;
}

static int check_tracker_server_ip(struct fast_task_info *pTask,
        const byte cmd)
{
    TrackerClusterServer **ppServer;
    TrackerClusterServer **ppEnd;

    ppEnd = g_tracker_servers.servers + g_tracker_servers.server_count;
    for (ppServer=g_tracker_servers.servers; ppServer<ppEnd; ppServer++)
    {
        if (fdfs_server_contain_ip(&(*ppServer)->server, pTask->client_ip))
        {
            break;
        }
    }

    if (ppServer == ppEnd)
    {
        logError("file: "__FILE__", line: %d, "
                "cmd: %d, client ip: %s not in tracker server ip list!",
                __LINE__, cmd, pTask->client_ip);
        pTask->send.ptr->length = sizeof(TrackerHeader);
        return EACCES;
    }

    return 0;
}

static int tracker_deal_server_delete_group(struct fast_task_info *pTask)
{
	char group_name[FDFS_GROUP_NAME_MAX_LEN + 1];
	int nPkgLen;

	nPkgLen = pTask->recv.ptr->length - sizeof(TrackerHeader);
	pTask->send.ptr->length = sizeof(TrackerHeader);
	if (nPkgLen != FDFS_GROUP_NAME_MAX_LEN)
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd=%d, client ip: %s, package size " \
			PKG_LEN_PRINTF_FORMAT" is not correct, " \
			"expect length: %d", __LINE__, \
			TRACKER_PROTO_CMD_SERVER_DELETE_GROUP, \
			pTask->client_ip, nPkgLen, FDFS_GROUP_NAME_MAX_LEN);
		return EINVAL;
	}

	memcpy(group_name, pTask->recv.ptr->data + sizeof(TrackerHeader),
            FDFS_GROUP_NAME_MAX_LEN);
	group_name[FDFS_GROUP_NAME_MAX_LEN] = '\0';
	return tracker_mem_delete_group(group_name);
}

static int tracker_deal_server_delete_storage(struct fast_task_info *pTask)
{
	char group_name[FDFS_GROUP_NAME_MAX_LEN + 1];
	char *pStorageId;
	FDFSGroupInfo *pGroup;
	int nPkgLen;

	nPkgLen = pTask->recv.ptr->length - sizeof(TrackerHeader);
	if (nPkgLen <= FDFS_GROUP_NAME_MAX_LEN)
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd=%d, client ip: %s, package size " \
			PKG_LEN_PRINTF_FORMAT" is not correct, " \
			"expect length > %d", __LINE__, \
			TRACKER_PROTO_CMD_SERVER_DELETE_STORAGE, \
			pTask->client_ip, nPkgLen, FDFS_GROUP_NAME_MAX_LEN);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}
	if (nPkgLen >= FDFS_GROUP_NAME_MAX_LEN + FDFS_STORAGE_ID_MAX_SIZE)
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd=%d, client ip: %s, package size " \
			PKG_LEN_PRINTF_FORMAT" is not correct, " \
			"expect length < %d", __LINE__, \
			TRACKER_PROTO_CMD_SERVER_DELETE_STORAGE, \
			pTask->client_ip, nPkgLen, \
			FDFS_GROUP_NAME_MAX_LEN + FDFS_STORAGE_ID_MAX_SIZE);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	pTask->recv.ptr->data[pTask->send.ptr->length] = '\0';
	memcpy(group_name, pTask->recv.ptr->data + sizeof(TrackerHeader),
			FDFS_GROUP_NAME_MAX_LEN);
	group_name[FDFS_GROUP_NAME_MAX_LEN] = '\0';
	pStorageId = pTask->recv.ptr->data + sizeof(TrackerHeader) +
			FDFS_GROUP_NAME_MAX_LEN;
	*(pStorageId + FDFS_STORAGE_ID_MAX_SIZE - 1) = '\0';
	pGroup = tracker_mem_get_group(group_name);
	if (pGroup == NULL)
	{
		logError("file: "__FILE__", line: %d, " \
			"client ip: %s, invalid group_name: %s", \
			__LINE__, pTask->client_ip, group_name);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return ENOENT;
	}

	pTask->send.ptr->length = sizeof(TrackerHeader);
	return tracker_mem_delete_storage(pGroup, pStorageId);
}

static int tracker_deal_server_set_trunk_server(struct fast_task_info *pTask)
{
	char group_name[FDFS_GROUP_NAME_MAX_LEN + 1];
	char *pStorageId;
	FDFSGroupInfo *pGroup;
	const FDFSStorageDetail *pTrunkServer;
	int nPkgLen;
	int result;

	nPkgLen = pTask->recv.ptr->length - sizeof(TrackerHeader);
	if (nPkgLen < FDFS_GROUP_NAME_MAX_LEN)
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd=%d, client ip: %s, package size " \
			PKG_LEN_PRINTF_FORMAT" is not correct, " \
			"expect length >= %d", __LINE__, \
			TRACKER_PROTO_CMD_SERVER_SET_TRUNK_SERVER, \
			pTask->client_ip, nPkgLen, FDFS_GROUP_NAME_MAX_LEN);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}
	if (nPkgLen >= FDFS_GROUP_NAME_MAX_LEN + FDFS_STORAGE_ID_MAX_SIZE)
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd=%d, client ip: %s, package size " \
			PKG_LEN_PRINTF_FORMAT" is not correct, " \
			"expect length < %d", __LINE__, \
			TRACKER_PROTO_CMD_SERVER_SET_TRUNK_SERVER, \
			pTask->client_ip, nPkgLen, \
			FDFS_GROUP_NAME_MAX_LEN + FDFS_STORAGE_ID_MAX_SIZE);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	pTask->recv.ptr->data[pTask->send.ptr->length] = '\0';
	memcpy(group_name, pTask->recv.ptr->data + sizeof(TrackerHeader),
			FDFS_GROUP_NAME_MAX_LEN);
	group_name[FDFS_GROUP_NAME_MAX_LEN] = '\0';
	pStorageId = pTask->recv.ptr->data + sizeof(TrackerHeader) +
			FDFS_GROUP_NAME_MAX_LEN;
	*(pStorageId + FDFS_STORAGE_ID_MAX_SIZE - 1) = '\0';
	pGroup = tracker_mem_get_group(group_name);
	if (pGroup == NULL)
	{
		logError("file: "__FILE__", line: %d, " \
			"client ip: %s, invalid group_name: %s", \
			__LINE__, pTask->client_ip, group_name);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return ENOENT;
	}

	pTrunkServer = tracker_mem_set_trunk_server(pGroup,
				pStorageId, &result);
	if (result == 0 && pTrunkServer != NULL)
	{
		int nIdLen;
		nIdLen = strlen(pTrunkServer->id) + 1;
		pTask->send.ptr->length = sizeof(TrackerHeader) + nIdLen;
		memcpy(pTask->send.ptr->data + sizeof(TrackerHeader),
			pTrunkServer->id, nIdLen);
	}
	else
	{
		if (result == 0)
		{
			result = ENOENT;
		}

		logError("file: "__FILE__", line: %d, " \
			"client ip: %s, set trunk server %s:%s fail, " \
			"errno: %d, error info: %s", __LINE__, \
			pTask->client_ip, group_name, pStorageId, \
			result, STRERROR(result));
		pTask->send.ptr->length = sizeof(TrackerHeader);
	}
	return result;
}

static int tracker_deal_active_test(struct fast_task_info *pTask)
{
	if (pTask->recv.ptr->length - sizeof(TrackerHeader) != 0)
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd=%d, client ip: %s, package size " \
			PKG_LEN_PRINTF_FORMAT" is not correct, " \
			"expect length 0", __LINE__, \
			FDFS_PROTO_CMD_ACTIVE_TEST, pTask->client_ip, \
			pTask->recv.ptr->length - (int)sizeof(TrackerHeader));
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	pTask->send.ptr->length = sizeof(TrackerHeader);
	return 0;
}

static int tracker_deal_join_leader(struct fast_task_info *pTask)
{
	TrackerClientInfo *pClientInfo;
    TrackerJoinLeaderBody *req;
    time_t up_time;
    int server_port;
    int server_index;

	pClientInfo = (TrackerClientInfo *)pTask->arg;
	if (pTask->recv.ptr->length != sizeof(TrackerHeader) +
            sizeof(TrackerJoinLeaderBody))
    {
        logError("file: "__FILE__", line: %d, "
                "cmd=%d, client ip: %s, package size "
                PKG_LEN_PRINTF_FORMAT" is not correct, "
                "expect body length %d", __LINE__,
                TRACKER_PROTO_CMD_TRACKER_JOIN_LEADER,
                pTask->client_ip, pTask->send.ptr->length -
                (int)sizeof(TrackerHeader),
                (int)sizeof(TrackerJoinLeaderBody));
        pTask->send.ptr->length = sizeof(TrackerHeader);
        return EINVAL;
    }

	if (!g_if_leader_self)
	{
		logError("file: "__FILE__", line: %d, "
			"cmd=%d, client ip: %s, i am not the leader!",
			__LINE__, TRACKER_PROTO_CMD_TRACKER_JOIN_LEADER,
			pTask->client_ip);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EOPNOTSUPP;
	}

    if (pClientInfo->peer_tracker != NULL)
    {
        logError("file: "__FILE__", line: %d, "
                "tracker ip: %s already joined!",
                __LINE__, pTask->client_ip);
        pTask->send.ptr->length = sizeof(TrackerHeader);
        return EEXIST;
    }

    req = (TrackerJoinLeaderBody *)(pTask->recv.ptr->data +
            sizeof(TrackerHeader));
    up_time = buff2long(req->up_time);
    server_port = buff2long(req->server_port);
    server_index = get_tracker_server_index(pTask->client_ip, server_port);
    if (server_index < 0)
    {
        logError("file: "__FILE__", line: %d, "
                "tracker %s:%u not exist!", __LINE__,
                pTask->client_ip, server_port);
        pTask->send.ptr->length = sizeof(TrackerHeader);
        return EACCES;
    }

    pClientInfo->peer_tracker = g_tracker_servers.servers[server_index];
    pClientInfo->peer_tracker->up_time = up_time;
    memcpy(pClientInfo->peer_tracker->version,
            req->version, FDFS_VERSION_SIZE);
    pClientInfo->peer_tracker->version[FDFS_VERSION_SIZE] = '\0';
    pTask->send.ptr->length = sizeof(TrackerHeader);
    return 0;
}

static int tracker_deal_ping_leader(struct fast_task_info *pTask)
{
    TrackerPingLeaderBody *req;
	FDFSGroupInfo **ppGroup;
	FDFSGroupInfo **ppEnd;
	int body_len;
    int trunk_server_chg_count;
	char *p;
	TrackerClientInfo *pClientInfo;

	pClientInfo = (TrackerClientInfo *)pTask->arg;
	if (pTask->recv.ptr->length != sizeof(TrackerHeader) +
            sizeof(TrackerPingLeaderBody))
    {
        logError("file: "__FILE__", line: %d, "
                "cmd=%d, client ip: %s, package size "
                PKG_LEN_PRINTF_FORMAT" is not correct, "
                "expect length %d", __LINE__,
                TRACKER_PROTO_CMD_TRACKER_PING_LEADER,
                pTask->client_ip, pTask->send.ptr->length -
                (int)sizeof(TrackerHeader),
                (int)sizeof(TrackerPingLeaderBody));
        pTask->send.ptr->length = sizeof(TrackerHeader);
        return EINVAL;
    }

	if (!g_if_leader_self)
	{
		logError("file: "__FILE__", line: %d, "
			"cmd=%d, client ip: %s, i am not the leader!",
			__LINE__, TRACKER_PROTO_CMD_TRACKER_PING_LEADER,
			pTask->client_ip);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EOPNOTSUPP;
	}

    if (pClientInfo->peer_tracker == NULL)
    {
        logError("file: "__FILE__", line: %d, "
                "tracker ip: %s NOT joined, please join leader first!",
                __LINE__, pTask->client_ip);
        pTask->send.ptr->length = sizeof(TrackerHeader);
        return EINVAL;
    }

    req = (TrackerPingLeaderBody *)(pTask->recv.ptr->data +
            sizeof(TrackerHeader));
    pClientInfo->peer_tracker->connection.alloc_count =
        buff2int(req->connection.sz_alloc_count);
    pClientInfo->peer_tracker->connection.current_count =
        buff2int(req->connection.sz_current_count);
    pClientInfo->peer_tracker->connection.max_count =
        buff2int(req->connection.sz_max_count);

    trunk_server_chg_count = g_trunk_server_chg_count;
	if (pClientInfo->chg_count.trunk_server == trunk_server_chg_count)
	{
		pTask->send.ptr->length = sizeof(TrackerHeader);
        pClientInfo->peer_tracker->last_heartbeat_time = g_current_time;
		return 0;
	}

	body_len = (FDFS_GROUP_NAME_MAX_LEN + FDFS_STORAGE_ID_MAX_SIZE) *
			g_groups.count;
	if (body_len + sizeof(TrackerHeader) > pTask->send.ptr->size)
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd=%d, client ip: %s, " \
			"exceeds max package size: %d!", \
			__LINE__, TRACKER_PROTO_CMD_TRACKER_PING_LEADER, \
			pTask->client_ip, pTask->send.ptr->size);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return ENOSPC;
	}

	p = pTask->send.ptr->data + sizeof(TrackerHeader);
	memset(p, 0, body_len);

	ppEnd = g_groups.sorted_groups + g_groups.count;
	for (ppGroup=g_groups.sorted_groups; ppGroup<ppEnd; ppGroup++)
    {
        memcpy(p, (*ppGroup)->group_name, FDFS_GROUP_NAME_MAX_LEN);
        p += FDFS_GROUP_NAME_MAX_LEN;

        if ((*ppGroup)->pTrunkServer != NULL)
        {
            memcpy(p, (*ppGroup)->pTrunkServer->id,
                    FDFS_STORAGE_ID_MAX_SIZE);
        }
        p += FDFS_STORAGE_ID_MAX_SIZE;
    }

	pTask->send.ptr->length = p - pTask->send.ptr->data;
	pClientInfo->chg_count.trunk_server = trunk_server_chg_count;
    pClientInfo->peer_tracker->last_heartbeat_time = g_current_time;
	return 0;
}

static int tracker_deal_reselect_leader(struct fast_task_info *pTask)
{
    int result;
    StorageIdentification *req;
    FDFSGroupInfo *pGroup;

	if (pTask->recv.ptr->length - sizeof(TrackerHeader) != sizeof(*req))
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd=%d, client ip: %s, package size " \
			PKG_LEN_PRINTF_FORMAT" is not correct, " \
			"expect length 0", __LINE__, \
			TRACKER_PROTO_CMD_TRACKER_NOTIFY_RESELECT_LEADER, \
			pTask->client_ip, \
			pTask->recv.ptr->length - (int)sizeof(TrackerHeader));
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

    pTask->send.ptr->length = sizeof(TrackerHeader);
	if (!g_if_leader_self)
	{
		logError("file: "__FILE__", line: %d, "
			"cmd=%d, client ip: %s, i am not the leader!", __LINE__,
            TRACKER_PROTO_CMD_TRACKER_NOTIFY_RESELECT_LEADER,
			pTask->client_ip);
		return EOPNOTSUPP;
	}

    req = (StorageIdentification *)(pTask->recv.ptr->
            data + sizeof(TrackerHeader));
    if ((result=tracker_check_storage_identification(pTask,
                    TRACKER_PROTO_CMD_TRACKER_NOTIFY_RESELECT_LEADER,
                    req, &pGroup)) != 0)
    {
        return result;
    }

    g_if_leader_self = false;
    g_tracker_servers.leader = NULL;
    g_tracker_leader_chg_count++;

    logWarning("file: "__FILE__", line: %d, "
            "client ip: %s, i be notified that two leaders occur, "
            "should re-select leader", __LINE__, pTask->client_ip);
    return 0;
}

static int tracker_unlock_by_client(struct fast_task_info *pTask)
{
	TrackerClientInfo *pClientInfo;

	pClientInfo = (TrackerClientInfo *)pTask->arg;
    if (pClientInfo->finish_callback == NULL ||
            !__sync_bool_compare_and_swap(&lock_by_client, 1, 0))
    {  //already unlocked
        return 0;
    }

	pClientInfo->finish_callback = NULL;
	tracker_mem_file_unlock();

	logDebug("file: "__FILE__", line: %d, "
		"unlock by client: %s, locked count: %d",
		__LINE__, pTask->client_ip, lock_by_client);

	return 0;
}

static int tracker_lock_by_client(struct fast_task_info *pTask)
{
	TrackerClientInfo *pClientInfo;

    if (!__sync_bool_compare_and_swap(&lock_by_client, 0, 1))
    {
        return EBUSY;
    }

	pClientInfo = (TrackerClientInfo *)pTask->arg;
    /* make sure to release lock */
	pClientInfo->finish_callback = tracker_unlock_by_client;

	tracker_mem_file_lock();  //avoid to read dirty data

	logDebug("file: "__FILE__", line: %d, "
		"lock by client: %s, locked count: %d",
		__LINE__, pTask->client_ip, lock_by_client);

	return 0;
}

/**
request package format:
	none
response package format:
	FDFS_PROTO_PKG_LEN_SIZE bytes: running time
	FDFS_PROTO_PKG_LEN_SIZE bytes: startup interval
	1 byte: if leader
*/
static int tracker_deal_get_tracker_status(struct fast_task_info *pTask)
{
	char *p;
	TrackerRunningStatus runningStatus;

	if (pTask->recv.ptr->length - sizeof(TrackerHeader) != 0)
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd=%d, client ip: %s, package size " \
			PKG_LEN_PRINTF_FORMAT" is not correct, " \
			"expect length %d", __LINE__, \
			TRACKER_PROTO_CMD_TRACKER_GET_STATUS, \
			pTask->client_ip, pTask->recv.ptr->length - \
			(int)sizeof(TrackerHeader), 0);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	if (g_groups.count <= 0)
	{
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return ENOENT;
	}

	tracker_calc_running_times(&runningStatus);

	p = pTask->send.ptr->data + sizeof(TrackerHeader);
	*p++= g_if_leader_self;  //if leader

	long2buff(runningStatus.running_time, p);
	p += FDFS_PROTO_PKG_LEN_SIZE;

	long2buff(runningStatus.restart_interval, p);
	p += FDFS_PROTO_PKG_LEN_SIZE;

	pTask->send.ptr->length = p - pTask->send.ptr->data;
	return 0;
}

static int tracker_deal_get_sys_files_start(struct fast_task_info *pTask)
{
	int result;
    int server_port;
    int server_index;
    TrackerClientInfo *pClientInfo;
    char formatted_ip[FORMATTED_IP_SIZE];

    pClientInfo = (TrackerClientInfo *)pTask->arg;
    if (pClientInfo->peer_tracker != NULL)
    {
        logError("file: "__FILE__", line: %d, "
                "client ip: %s, already started",
                __LINE__, pTask->client_ip);
        pTask->send.ptr->length = sizeof(TrackerHeader);
        return EINPROGRESS;
    }

	if (pTask->recv.ptr->length - sizeof(TrackerHeader) != 8)
    {
        logError("file: "__FILE__", line: %d, "
                "cmd=%d, client ip: %s, package size "
                PKG_LEN_PRINTF_FORMAT" is not correct, "
                "expect length %d", __LINE__,
                TRACKER_PROTO_CMD_TRACKER_GET_SYS_FILES_START,
                pTask->client_ip, pTask->recv.ptr->length -
                (int)sizeof(TrackerHeader), 8);
        pTask->send.ptr->length = sizeof(TrackerHeader);
        return EINVAL;
    }

    server_port = buff2long(pTask->recv.ptr->data + sizeof(TrackerHeader));
    if ((server_index=get_tracker_server_index(pTask->
                    client_ip, server_port)) < 0)
    {
        format_ip_address(pTask->client_ip, formatted_ip);
        logError("file: "__FILE__", line: %d, "
                "tracker %s:%u not exist!", __LINE__,
                formatted_ip, server_port);
        return EACCES;
    }

	pTask->send.ptr->length = sizeof(TrackerHeader);
	if (g_groups.count == 0)
	{
		return ENOENT;
	}

	if ((result=tracker_save_sys_files()) != 0)
	{
		return result == ENOENT ? EACCES: result;
	}

	if ((result=tracker_lock_by_client(pTask)) == 0)
    {
        pClientInfo->peer_tracker = g_tracker_servers.servers[server_index];
    }

    return result;
}

static int tracker_deal_get_sys_files_end(struct fast_task_info *pTask)
{
	TrackerClientInfo *pClientInfo;

	pClientInfo = (TrackerClientInfo *)pTask->arg;
    if (pClientInfo->peer_tracker == NULL)
    {
        logError("file: "__FILE__", line: %d, "
                "client ip: %s, unauthorized access",
                __LINE__, pTask->client_ip);
        pTask->send.ptr->length = sizeof(TrackerHeader);
        return EPERM;
    }

	if (pTask->recv.ptr->length - sizeof(TrackerHeader) != 0)
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd=%d, client ip: %s, package size " \
			PKG_LEN_PRINTF_FORMAT" is not correct, " \
			"expect length %d", __LINE__, \
			TRACKER_PROTO_CMD_TRACKER_GET_SYS_FILES_END, \
			pTask->client_ip, pTask->recv.ptr->length - \
			(int)sizeof(TrackerHeader), 0);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	pTask->send.ptr->length = sizeof(TrackerHeader);
    pClientInfo->peer_tracker = NULL;
	return tracker_unlock_by_client(pTask);
}

/**
request package format:
	1 byte: filename index based 0
	FDFS_PROTO_PKG_LEN_SIZE bytes: offset
response package format:
	FDFS_PROTO_PKG_LEN_SIZE bytes: file size
	file size: file content
*/
static int tracker_deal_get_one_sys_file(struct fast_task_info *pTask)
{
#define TRACKER_READ_BYTES_ONCE  (TRACKER_MAX_PACKAGE_SIZE - \
			FDFS_PROTO_PKG_LEN_SIZE - sizeof(TrackerHeader) - 1)
	int result;
	int index;
	struct stat file_stat;
	int64_t offset;
	int64_t read_bytes;
	int64_t bytes;
	char full_filename[MAX_PATH_SIZE];
	char *p;
	TrackerClientInfo *pClientInfo;

	pClientInfo = (TrackerClientInfo *)pTask->arg;
    if (pClientInfo->peer_tracker == NULL)
    {
        logError("file: "__FILE__", line: %d, "
                "client ip: %s, unauthorized access",
                __LINE__, pTask->client_ip);
        pTask->send.ptr->length = sizeof(TrackerHeader);
        return EPERM;
    }

	if (pTask->recv.ptr->length - sizeof(TrackerHeader) != 1+FDFS_PROTO_PKG_LEN_SIZE)
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd=%d, client ip: %s, package size " \
			PKG_LEN_PRINTF_FORMAT" is not correct, " \
			"expect length %d", __LINE__, \
			TRACKER_PROTO_CMD_TRACKER_GET_ONE_SYS_FILE, \
			pTask->client_ip, pTask->recv.ptr->length - \
			(int)sizeof(TrackerHeader), 1+FDFS_PROTO_PKG_LEN_SIZE);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	p = pTask->send.ptr->data + sizeof(TrackerHeader);
	index = *p++;
	offset = buff2long(p);

	if (index < 0 || index >= TRACKER_SYS_FILE_COUNT)
	{
		logError("file: "__FILE__", line: %d, " \
			"client ip: %s, invalid index: %d", \
			__LINE__, pTask->client_ip, index);

		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

    fc_get_one_subdir_full_filename(SF_G_BASE_PATH_STR, SF_G_BASE_PATH_LEN,
            "data", 4, g_tracker_sys_filenames[index],
            strlen(g_tracker_sys_filenames[index]), full_filename);
	if (stat(full_filename, &file_stat) != 0)
	{
		result = errno != 0 ? errno : ENOENT;
		logError("file: "__FILE__", line: %d, " \
			"client ip:%s, call stat file %s fail, " \
			"errno: %d, error info: %s", \
			__LINE__, pTask->client_ip, full_filename,
			result, STRERROR(result));
		return result;
	}

	if (offset < 0 || offset > file_stat.st_size)
	{
		logError("file: "__FILE__", line: %d, " \
			"client ip: %s, invalid offset: %"PRId64
			" < 0 or > %"PRId64,  \
			__LINE__, pTask->client_ip, offset, \
			(int64_t)file_stat.st_size);

		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	read_bytes = file_stat.st_size - offset;
	if (read_bytes > TRACKER_READ_BYTES_ONCE)
	{
		read_bytes = TRACKER_READ_BYTES_ONCE;
	}

	p = pTask->send.ptr->data + sizeof(TrackerHeader);
	long2buff(file_stat.st_size, p);
	p += FDFS_PROTO_PKG_LEN_SIZE;

    if (read_bytes > 0)
    {
        bytes = read_bytes + 1;
        if ((result=getFileContentEx(full_filename, \
                        p, offset, &bytes)) != 0)
        {
            pTask->send.ptr->length = sizeof(TrackerHeader);
            return result;
        }

        if (bytes != read_bytes)
        {
            logError("file: "__FILE__", line: %d, " \
                    "client ip: %s, read bytes: %"PRId64
                    " != expect bytes: %"PRId64,  \
                    __LINE__, pTask->client_ip, bytes, read_bytes);

            pTask->send.ptr->length = sizeof(TrackerHeader);
            return EIO;
        }
    }

	p += read_bytes;
	pTask->send.ptr->length = p - pTask->send.ptr->data;
	return 0;
}

static int tracker_deal_storage_report_ip_changed(struct fast_task_info *pTask)
{
	char group_name[FDFS_GROUP_NAME_MAX_LEN + 1];
	FDFSGroupInfo *pGroup;
	char *pOldIpAddr;
	char *pNewIpAddr;

	if (g_use_storage_id)
    {
        logError("file: "__FILE__", line: %d, "
                "client ip: %s, do NOT support ip changed adjust "
                "because cluster use server ID instead of "
                "IP address", __LINE__, pTask->client_ip);
        return EOPNOTSUPP;
    }

	if (pTask->recv.ptr->length - sizeof(TrackerHeader) !=
			FDFS_GROUP_NAME_MAX_LEN + 2 * IP_ADDRESS_SIZE)
	{
		logError("file: "__FILE__", line: %d, "
			"cmd=%d, client ip: %s, package size "
			PKG_LEN_PRINTF_FORMAT" is not correct, "
			"expect length = %d", __LINE__,
			TRACKER_PROTO_CMD_STORAGE_REPORT_IP_CHANGED,
			pTask->client_ip, pTask->recv.ptr->length -
			(int)sizeof(TrackerHeader),
			FDFS_GROUP_NAME_MAX_LEN + 2 * IP_ADDRESS_SIZE);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	memcpy(group_name, pTask->recv.ptr->data + sizeof(TrackerHeader),
			FDFS_GROUP_NAME_MAX_LEN);
	*(group_name + FDFS_GROUP_NAME_MAX_LEN) = '\0';

	pOldIpAddr = pTask->recv.ptr->data + sizeof(TrackerHeader) +
			FDFS_GROUP_NAME_MAX_LEN;
	*(pOldIpAddr + (IP_ADDRESS_SIZE - 1)) = '\0';

	pNewIpAddr = pOldIpAddr + IP_ADDRESS_SIZE;
	*(pNewIpAddr + (IP_ADDRESS_SIZE - 1)) = '\0';

	pGroup = tracker_mem_get_group(group_name);
	if (pGroup == NULL)
	{
		logError("file: "__FILE__", line: %d, "
			"client ip: %s, invalid group_name: %s",
			__LINE__, pTask->client_ip, group_name);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return ENOENT;
	}

	if (strcmp(pNewIpAddr, pTask->client_ip) != 0)
	{
		logError("file: "__FILE__", line: %d, "
			"client ip: %s, group_name: %s, "
			"new ip address %s != client ip address %s",
			__LINE__, pTask->client_ip, group_name,
			pNewIpAddr, pTask->client_ip);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	pTask->send.ptr->length = sizeof(TrackerHeader);
	return tracker_mem_storage_ip_changed(pGroup,
			pOldIpAddr, pNewIpAddr);
}

static int tracker_deal_storage_sync_notify(struct fast_task_info *pTask)
{
	TrackerStorageSyncReqBody *pBody;
	char sync_src_id[FDFS_STORAGE_ID_MAX_SIZE];
	bool bSaveStorages;
	TrackerClientInfo *pClientInfo;
	
	pClientInfo = (TrackerClientInfo *)pTask->arg;
	if (pTask->recv.ptr->length  - sizeof(TrackerHeader) !=
			sizeof(TrackerStorageSyncReqBody))
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd: %d, client ip: %s, package size " \
			PKG_LEN_PRINTF_FORMAT" is not correct, " \
			"expect length: %d", __LINE__, \
			TRACKER_PROTO_CMD_STORAGE_SYNC_NOTIFY, \
			pTask->client_ip, pTask->recv.ptr->length - \
			(int)sizeof(TrackerHeader),
			(int)sizeof(TrackerStorageSyncReqBody));
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	pBody=(TrackerStorageSyncReqBody *)(pTask->recv.ptr->data +
            sizeof(TrackerHeader));
	if (*(pBody->src_id) == '\0')
	{
	if (pClientInfo->pStorage->status == FDFS_STORAGE_STATUS_INIT ||
	    pClientInfo->pStorage->status == FDFS_STORAGE_STATUS_WAIT_SYNC ||
	    pClientInfo->pStorage->status == FDFS_STORAGE_STATUS_SYNCING)
	{
		pClientInfo->pStorage->status = FDFS_STORAGE_STATUS_ONLINE;
		pClientInfo->pGroup->chg_count++;
		tracker_save_storages();
	}

		pTask->send.ptr->length = sizeof(TrackerHeader);
		return 0;
	}

	bSaveStorages = false;
	if (pClientInfo->pStorage->status == FDFS_STORAGE_STATUS_INIT)
	{
		pClientInfo->pStorage->status = FDFS_STORAGE_STATUS_WAIT_SYNC;
		pClientInfo->pGroup->chg_count++;
		bSaveStorages = true;
	}

	if (pClientInfo->pStorage->psync_src_server == NULL)
	{
		memcpy(sync_src_id, pBody->src_id,
				FDFS_STORAGE_ID_MAX_SIZE);
		sync_src_id[FDFS_STORAGE_ID_MAX_SIZE - 1] = '\0';

		pClientInfo->pStorage->psync_src_server =
			tracker_mem_get_storage(pClientInfo->pGroup,
				sync_src_id);
		if (pClientInfo->pStorage->psync_src_server == NULL)
		{
			logError("file: "__FILE__", line: %d, " \
				"client ip: %s, " \
				"sync src server: %s not exists", \
				__LINE__, pTask->client_ip, \
				sync_src_id);
			pTask->send.ptr->length = sizeof(TrackerHeader);
			return ENOENT;
		}

		if (pClientInfo->pStorage->psync_src_server->status == \
			FDFS_STORAGE_STATUS_DELETED)
		{
			logError("file: "__FILE__", line: %d, " \
				"client ip: %s, " \
				"sync src server: %s already be deleted", \
				__LINE__, pTask->client_ip, \
				sync_src_id);
			pTask->send.ptr->length = sizeof(TrackerHeader);
			return ENOENT;
		}

		if (pClientInfo->pStorage->psync_src_server->status == \
			FDFS_STORAGE_STATUS_IP_CHANGED)
		{
			logError("file: "__FILE__", line: %d, " \
				"client ip: %s, the ip address of " \
				"the sync src server: %s changed", \
				__LINE__, pTask->client_ip, \
				sync_src_id);
			pTask->send.ptr->length = sizeof(TrackerHeader);
			return ENOENT;
		}

		pClientInfo->pStorage->sync_until_timestamp = \
				(int)buff2long(pBody->until_timestamp);
		bSaveStorages = true;
	}

	if (bSaveStorages)
	{
		tracker_save_storages();
	}

	pTask->send.ptr->length = sizeof(TrackerHeader);
	return 0;
}

static inline int64_t calc_reserved_space(int64_t total_mb)
{
    if (g_storage_reserved_space.flag == TRACKER_STORAGE_RESERVED_SPACE_FLAG_MB)
    {
        return g_storage_reserved_space.rs.mb;
    }
    else
    {
        return total_mb * g_storage_reserved_space.rs.ratio;
    }
}

#define ENCODE_STORAGE_FIELDS(ppServer, pDest) \
    pDest->status = (*ppServer)->status;   \
    pDest->rw_mode = (*ppServer)->rw_mode; \
    strcpy(pDest->id, (*ppServer)->id);    \
    strcpy(pDest->ip_addr, fdfs_get_ipaddr_by_peer_ip( \
                &(*ppServer)->ip_addrs, pTask->client_ip)); \
    if ((*ppServer)->psync_src_server != NULL) \
    { \
        strcpy(pDest->src_id, (*ppServer)->psync_src_server->id); \
    } \
    memcpy(pDest->version, (*ppServer)->version, FDFS_VERSION_SIZE); \
    long2buff((*ppServer)->join_time, pDest->sz_join_time); \
    long2buff((*ppServer)->up_time, pDest->sz_up_time);   \
    long2buff((*ppServer)->total_mb, pDest->sz_total_mb); \
    long2buff((*ppServer)->free_mb, pDest->sz_free_mb);   \
    long2buff(calc_reserved_space((*ppServer)->total_mb), \
            pDest->sz_reserved_mb); \
    long2buff((*ppServer)->upload_priority, \
            pDest->sz_upload_priority);     \
	long2buff((*ppServer)->storage_port, \
            pDest->sz_storage_port);     \
	long2buff((*ppServer)->store_path_count, \
            pDest->sz_store_path_count);     \
	long2buff((*ppServer)->subdir_count_per_path, \
            pDest->sz_subdir_count_per_path);     \
	long2buff((*ppServer)->current_write_path,  \
            pDest->sz_current_write_path);      \
    pDest->if_trunk_server = (pGroup->pTrunkServer == *ppServer)

static void encode_storage_stat(FDFSStorageStat *pStorageStat,
        FDFSStorageStatBuff *pStatBuff)
{
    int2buff(pStorageStat->connection.alloc_count,
            pStatBuff->connection.sz_alloc_count);
    int2buff(pStorageStat->connection.current_count,
            pStatBuff->connection.sz_current_count);
    int2buff(pStorageStat->connection.max_count,
            pStatBuff->connection.sz_max_count);

    long2buff(pStorageStat->total_upload_count,
            pStatBuff->sz_total_upload_count);
    long2buff(pStorageStat->success_upload_count,
            pStatBuff->sz_success_upload_count);
    long2buff(pStorageStat->total_append_count,
            pStatBuff->sz_total_append_count);
    long2buff(pStorageStat->success_append_count,
            pStatBuff->sz_success_append_count);
    long2buff(pStorageStat->total_modify_count,
            pStatBuff->sz_total_modify_count);
    long2buff(pStorageStat->success_modify_count,
            pStatBuff->sz_success_modify_count);
    long2buff(pStorageStat->total_truncate_count,
            pStatBuff->sz_total_truncate_count);
    long2buff(pStorageStat->success_truncate_count,
            pStatBuff->sz_success_truncate_count);
    long2buff(pStorageStat->total_set_meta_count,
            pStatBuff->sz_total_set_meta_count);
    long2buff(pStorageStat->success_set_meta_count,
            pStatBuff->sz_success_set_meta_count);
    long2buff(pStorageStat->total_delete_count,
            pStatBuff->sz_total_delete_count);
    long2buff(pStorageStat->success_delete_count,
            pStatBuff->sz_success_delete_count);
    long2buff(pStorageStat->total_download_count,
            pStatBuff->sz_total_download_count);
    long2buff(pStorageStat->success_download_count,
            pStatBuff->sz_success_download_count);
    long2buff(pStorageStat->total_get_meta_count,
            pStatBuff->sz_total_get_meta_count);
    long2buff(pStorageStat->success_get_meta_count,
            pStatBuff->sz_success_get_meta_count);
    long2buff(pStorageStat->last_source_update,
            pStatBuff->sz_last_source_update);
    long2buff(pStorageStat->last_sync_update,
            pStatBuff->sz_last_sync_update);
    long2buff(pStorageStat->last_synced_timestamp,
            pStatBuff->sz_last_synced_timestamp);
    long2buff(pStorageStat->total_create_link_count,
            pStatBuff->sz_total_create_link_count);
    long2buff(pStorageStat->success_create_link_count,
            pStatBuff->sz_success_create_link_count);
    long2buff(pStorageStat->total_delete_link_count,
            pStatBuff->sz_total_delete_link_count);
    long2buff(pStorageStat->success_delete_link_count,
            pStatBuff->sz_success_delete_link_count);
    long2buff(pStorageStat->total_upload_bytes,
            pStatBuff->sz_total_upload_bytes);
    long2buff(pStorageStat->success_upload_bytes,
            pStatBuff->sz_success_upload_bytes);
    long2buff(pStorageStat->total_append_bytes,
            pStatBuff->sz_total_append_bytes);
    long2buff(pStorageStat->success_append_bytes,
            pStatBuff->sz_success_append_bytes);
    long2buff(pStorageStat->total_modify_bytes,
            pStatBuff->sz_total_modify_bytes);
    long2buff(pStorageStat->success_modify_bytes,
            pStatBuff->sz_success_modify_bytes);
    long2buff(pStorageStat->total_download_bytes,
            pStatBuff->sz_total_download_bytes);
    long2buff(pStorageStat->success_download_bytes,
            pStatBuff->sz_success_download_bytes);
    long2buff(pStorageStat->total_sync_in_bytes,
            pStatBuff->sz_total_sync_in_bytes);
    long2buff(pStorageStat->success_sync_in_bytes,
            pStatBuff->sz_success_sync_in_bytes);
    long2buff(pStorageStat->total_sync_out_bytes,
            pStatBuff->sz_total_sync_out_bytes);
    long2buff(pStorageStat->success_sync_out_bytes,
            pStatBuff->sz_success_sync_out_bytes);
    long2buff(pStorageStat->total_file_open_count,
            pStatBuff->sz_total_file_open_count);
    long2buff(pStorageStat->success_file_open_count,
            pStatBuff->sz_success_file_open_count);
    long2buff(pStorageStat->total_file_read_count,
            pStatBuff->sz_total_file_read_count);
    long2buff(pStorageStat->success_file_read_count,
            pStatBuff->sz_success_file_read_count);
    long2buff(pStorageStat->total_file_write_count,
            pStatBuff->sz_total_file_write_count);
    long2buff(pStorageStat->success_file_write_count,
            pStatBuff->sz_success_file_write_count);
    long2buff(pStorageStat->last_heart_beat_time,
            pStatBuff->sz_last_heart_beat_time);
}

/**
pkg format:
Header
FDFS_GROUP_NAME_MAX_LEN bytes: group_name
**/
static int tracker_deal_server_list_group_storages(struct fast_task_info *pTask)
{
	char group_name[FDFS_GROUP_NAME_MAX_LEN + 1];
	char storage_id[FDFS_STORAGE_ID_MAX_SIZE];
	char *pStorageId;
	FDFSGroupInfo *pGroup;
	FDFSStorageDetail **ppServer;
	FDFSStorageDetail **ppEnd;
	TrackerStorageStatIPv4 *pIPv4Dest = NULL;
	TrackerStorageStatIPv6 *pIPv6Dest = NULL;
	FDFSStorageStatBuff *pStatBuff;
	int nPkgLen;
	int id_len;
    int struct_size;
    int expected_buffer_size;
    int max_count;
    int count;
    int result;

	nPkgLen = pTask->recv.ptr->length - sizeof(TrackerHeader);
	if (nPkgLen < FDFS_GROUP_NAME_MAX_LEN || \
		nPkgLen >= FDFS_GROUP_NAME_MAX_LEN + FDFS_STORAGE_ID_MAX_SIZE)
	{
		logError("file: "__FILE__", line: %d, " \
				"cmd=%d, client ip: %s, package size " \
				PKG_LEN_PRINTF_FORMAT" is not correct, " \
				"expect length >= %d && <= %d", __LINE__, \
				TRACKER_PROTO_CMD_SERVER_LIST_STORAGE, \
				pTask->client_ip,  \
				nPkgLen, FDFS_GROUP_NAME_MAX_LEN, \
				FDFS_GROUP_NAME_MAX_LEN + FDFS_STORAGE_ID_MAX_SIZE);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	memcpy(group_name, pTask->recv.ptr->data + sizeof(TrackerHeader),
			FDFS_GROUP_NAME_MAX_LEN);
	*(group_name + FDFS_GROUP_NAME_MAX_LEN) = '\0';
	pGroup = tracker_mem_get_group(group_name);
	if (pGroup == NULL)
	{
		logError("file: "__FILE__", line: %d, " \
			"client ip: %s, invalid group_name: %s", \
			__LINE__, pTask->client_ip, group_name);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return ENOENT;
	}

    struct_size = (g_response_ip_addr_size == IPV4_ADDRESS_SIZE) ?
        sizeof(TrackerStorageStatIPv4) : sizeof(TrackerStorageStatIPv6);
	if (nPkgLen > FDFS_GROUP_NAME_MAX_LEN)
	{
		id_len = nPkgLen - FDFS_GROUP_NAME_MAX_LEN;
		if (id_len >= sizeof(storage_id))
		{
			id_len = sizeof(storage_id) - 1;
		}
		pStorageId = storage_id;
		memcpy(pStorageId, pTask->recv.ptr->data + sizeof(TrackerHeader) +
			FDFS_GROUP_NAME_MAX_LEN, id_len);
		*(pStorageId + id_len) = '\0';
	}
	else
    {
        pStorageId = NULL;

        expected_buffer_size = sizeof(TrackerHeader) +
            pGroup->storage_count * struct_size;
        if (pTask->send.ptr->size < expected_buffer_size)
        {
            if ((result=sf_set_task_send_buffer_size(pTask,
                            expected_buffer_size)) != 0)
            {
                return result;
            }
        }
    }

    max_count = (pTask->send.ptr->size - sizeof(TrackerHeader)) / struct_size;
	memset(pTask->send.ptr->data + sizeof(TrackerHeader), 0,
			pTask->send.ptr->size - sizeof(TrackerHeader));
    if (g_response_ip_addr_size == IPV4_ADDRESS_SIZE)
    {
        pIPv4Dest = (TrackerStorageStatIPv4 *)(pTask->
                send.ptr->data + sizeof(TrackerHeader));
    }
    else
    {
        pIPv6Dest = (TrackerStorageStatIPv6 *)(pTask->
                send.ptr->data + sizeof(TrackerHeader));
    }

    count = 0;
	ppEnd = pGroup->sorted_servers + pGroup->storage_count;
	for (ppServer=pGroup->sorted_servers; ppServer<ppEnd;
			ppServer++)
	{
		if (pStorageId != NULL && strcmp(pStorageId,
					(*ppServer)->id) != 0)
		{
			continue;
		}

        if (count >= max_count)
        {
            pTask->send.ptr->length = sizeof(TrackerHeader);
            return ENOSPC;
        }

        if (g_response_ip_addr_size == IPV4_ADDRESS_SIZE)
        {
            pStatBuff = &(pIPv4Dest->stat_buff);
            ENCODE_STORAGE_FIELDS(ppServer, pIPv4Dest);
            pIPv4Dest++;
        }
        else
        {
            pStatBuff = &(pIPv6Dest->stat_buff);
            ENCODE_STORAGE_FIELDS(ppServer, pIPv6Dest);
            pIPv6Dest++;
        }

        encode_storage_stat(&(*ppServer)->stat, pStatBuff);
        ++count;
	}

	if (pStorageId != NULL && count == 0)
    {
        pTask->send.ptr->length = sizeof(TrackerHeader);
        return ENOENT;
    }

    pTask->send.ptr->length = sizeof(TrackerHeader) + count * struct_size;
    return 0;
}

static int tracker_deal_server_get_leader(struct fast_task_info *pTask)
{
    TrackerClusterServer *leader;
    ConnectionInfo *conn;
    ConnectionInfo *end;
    int ip_type;
    char *resp_body;

	if (pTask->recv.ptr->length != sizeof(TrackerHeader))
    {
        logError("file: "__FILE__", line: %d, "
                "cmd=%d, client ip: %s, package size "
                PKG_LEN_PRINTF_FORMAT" is not correct, "
                "expect length 0", __LINE__,
                TRACKER_PROTO_CMD_SERVER_GET_LEADER,
                pTask->client_ip, pTask->recv.ptr->length -
                (int)sizeof(TrackerHeader));
        pTask->send.ptr->length = sizeof(TrackerHeader);
        return EINVAL;
    }

    leader = g_tracker_servers.leader;
    if (leader == NULL)
    {
        logWarning("file: "__FILE__", line: %d, "
                "cmd=%d, client ip: %s, no leader!",
                __LINE__, TRACKER_PROTO_CMD_SERVER_GET_LEADER,
                pTask->client_ip);
        pTask->send.ptr->length = sizeof(TrackerHeader);
        return ENOENT;
    }

    if (leader->server.count == 1)
    {
        conn = leader->server.connections;
    }
    else
    {
        ip_type = fdfs_get_ip_type(pTask->client_ip);
        end = leader->server.connections + leader->server.count;
        for (conn=leader->server.connections; conn<end; conn++)
        {
            if (fdfs_get_ip_type(conn->ip_addr) == ip_type)
            {
                break;
            }
        }

        if (conn == end)
        {
            conn = leader->server.connections;
        }
    }

    resp_body = pTask->send.ptr->data + sizeof(TrackerHeader);
    format_ip_port(conn->ip_addr, conn->port, resp_body);
    pTask->send.ptr->length = sizeof(TrackerHeader) + strlen(resp_body);
    return 0;
}

static int tracker_deal_server_tracker_cluster_stat(struct fast_task_info *pTask)
{
    TrackerStatFilter filter;
    TrackerClusterStatRespHeader *stat_header;
    TrackerClusterStatRespBodyPart *body_start;
    TrackerClusterStatRespBodyPart *body_part;
    TrackerClusterServer **ppServer;
    TrackerClusterServer **ppEnd;

	if (pTask->recv.ptr->length != sizeof(TrackerHeader) +
            sizeof(TrackerStatFilter))
    {
        logError("file: "__FILE__", line: %d, "
                "cmd=%d, client ip: %s, package size "
                PKG_LEN_PRINTF_FORMAT" is not correct, "
                "expect length %d", __LINE__,
                TRACKER_PROTO_CMD_SERVER_TRACKER_CLUSTER_STAT,
                pTask->client_ip, pTask->recv.ptr->length -
                (int)sizeof(TrackerHeader),
                (int)sizeof(TrackerStatFilter));
        pTask->send.ptr->length = sizeof(TrackerHeader);
        return EINVAL;
    }

	if (!g_if_leader_self)
    {
        logError("file: "__FILE__", line: %d, "
                "cmd=%d, client ip: %s, i am not the leader!",
                __LINE__, TRACKER_PROTO_CMD_SERVER_TRACKER_CLUSTER_STAT,
                pTask->client_ip);
        pTask->send.ptr->length = sizeof(TrackerHeader);
        return EOPNOTSUPP;
    }

    filter = *((TrackerStatFilter *)(pTask->recv.ptr->data +
                sizeof(TrackerHeader)));
    stat_header = (TrackerClusterStatRespHeader *)(
            pTask->send.ptr->data + sizeof(TrackerHeader));
    body_start = (TrackerClusterStatRespBodyPart *)(stat_header + 1);
    ppEnd = g_tracker_servers.servers + g_tracker_servers.server_count;
    for (ppServer=g_tracker_servers.servers, body_part=body_start;
            ppServer<ppEnd; ppServer++)
    {
        if (*ppServer == g_tracker_servers.leader)
        {
            body_part->is_leader = 1;
            body_part->is_active = 1;
        }
        else
        {
            body_part->is_leader = 0;
            body_part->is_active = (g_current_time - (*ppServer)->
                    last_heartbeat_time <= 3 ? 1 : 0);
        }

        if ((filter.filter_by & FDFS_TRACKER_STAT_FILTER_BY_IS_LEADER))
        {
            if (body_part->is_leader != filter.is_leader)
            {
                continue;
            }
        }
        if ((filter.filter_by & FDFS_TRACKER_STAT_FILTER_BY_IS_ACTIVE))
        {
            if (body_part->is_active != filter.is_active)
            {
                continue;
            }
        }

        format_ip_port((*ppServer)->server.connections[0].ip_addr,
                (*ppServer)->server.connections[0].port, body_part->host);
        int2buff((*ppServer)->connection.alloc_count,
                body_part->connection.sz_alloc_count);
        int2buff((*ppServer)->connection.current_count,
                body_part->connection.sz_current_count);
        int2buff((*ppServer)->connection.max_count,
                body_part->connection.sz_max_count);
        memcpy(body_part->version, (*ppServer)->version,
                FDFS_VERSION_SIZE);
        long2buff((*ppServer)->up_time, body_part->up_time);
        long2buff((*ppServer)->last_heartbeat_time,
                body_part->last_heartbeat_time);
        body_part++;
    }

    stat_header->count = body_part - body_start;
    pTask->send.ptr->length = (char *)body_part - pTask->send.ptr->data;
    return 0;
}

static int tracker_deal_server_storage_cluster_stat(struct fast_task_info *task)
{
    StorageStatFilter filter;
    StorageClusterStatRespHeader *stat_header;
    StorageClusterStatRespBodyPart *body_start;
    StorageClusterStatRespBodyPart *body_part;
	FDFSGroupInfo **ppGroup;
	FDFSGroupInfo **ppGroupEnd;
	FDFSStorageDetail **ppServer;
	FDFSStorageDetail **ppServerEnd;
    int total_storage_count;
    int max_resp_len;
    int result;

	if (task->recv.ptr->length != sizeof(TrackerHeader) +
            sizeof(StorageStatFilter))
    {
        logError("file: "__FILE__", line: %d, "
                "cmd=%d, client ip: %s, package size "
                PKG_LEN_PRINTF_FORMAT" is not correct, "
                "expect length %d", __LINE__,
                TRACKER_PROTO_CMD_SERVER_STORAGE_CLUSTER_STAT,
                task->client_ip, task->recv.ptr->length -
                (int)sizeof(TrackerHeader),
                (int)sizeof(StorageStatFilter));
        task->send.ptr->length = sizeof(TrackerHeader);
        return EINVAL;
    }

    total_storage_count = 0;
	ppGroupEnd = g_groups.sorted_groups + g_groups.count;
	for (ppGroup=g_groups.sorted_groups; ppGroup<ppGroupEnd; ppGroup++)
    {
        total_storage_count += (*ppGroup)->storage_count;
    }

    max_resp_len = sizeof(TrackerHeader) + sizeof(*stat_header) +
        sizeof(*body_start) * total_storage_count;
	if (SF_CTX->net_buffer_cfg.max_buff_size < max_resp_len)
    {
        logError("file: "__FILE__", line: %d, "
                "cmd=%d, client ip: %s, task buffer size: %d is too small"
                " < %d", __LINE__, TRACKER_PROTO_CMD_SERVER_STORAGE_CLUSTER_STAT,
                task->client_ip, SF_CTX->net_buffer_cfg.max_buff_size, max_resp_len);
        task->send.ptr->length = sizeof(TrackerHeader);
        return EINVAL;
    }
    if (task->send.ptr->size < max_resp_len)
    {
        if ((result=sf_set_task_send_buffer_size(task, max_resp_len)) != 0)
        {
            return result;
        }
    }

    filter = *((StorageStatFilter *)(task->recv.ptr->data +
                sizeof(TrackerHeader)));
    stat_header = (StorageClusterStatRespHeader *)(
            task->send.ptr->data + sizeof(TrackerHeader));
    body_start = (StorageClusterStatRespBodyPart *)(stat_header + 1);
    body_part = body_start;
	for (ppGroup=g_groups.sorted_groups; ppGroup<ppGroupEnd; ppGroup++)
    {
        ppServerEnd = (*ppGroup)->sorted_servers + (*ppGroup)->storage_count;
        for (ppServer=(*ppGroup)->sorted_servers;
                ppServer<ppServerEnd; ppServer++)
        {
            if (g_if_use_trunk_file)
            {
                if ((*ppGroup)->pTrunkServer == *ppServer)
                {
                    body_part->is_trunk_server = 1;
                }
                else
                {
                    body_part->is_trunk_server = 0;
                }

                if ((filter.filter_by & FDFS_STORAGE_STAT_FILTER_BY_IS_TRUNK_SERVER))
                {
                    if (body_part->is_trunk_server != filter.is_trunk_server)
                    {
                        continue;
                    }
                }
            }
            else
            {
                body_part->is_trunk_server = 0;
            }

            if ((filter.filter_by & FDFS_STORAGE_STAT_FILTER_BY_STATUS))
            {
                if (filter.op_type == '=')
                {
                    if ((*ppServer)->status != filter.status)
                    {
                        continue;
                    }
                }
                else if (filter.op_type == '!')
                {
                    if ((*ppServer)->status == filter.status)
                    {
                        continue;
                    }
                }
                else
                {
                    continue;
                }
            }

            strcpy(body_part->id, (*ppServer)->id);
            body_part->status = (*ppServer)->status;
            format_ip_port(fdfs_get_ipaddr_by_peer_ip(&(*ppServer)->ip_addrs,
                        task->client_ip), (*ppServer)->storage_port,
                    body_part->host);
            int2buff((*ppServer)->stat.connection.alloc_count,
                    body_part->connection.sz_alloc_count);
            int2buff((*ppServer)->stat.connection.current_count,
                    body_part->connection.sz_current_count);
            int2buff((*ppServer)->stat.connection.max_count,
                    body_part->connection.sz_max_count);
            memcpy(body_part->version, (*ppServer)->version,
                    FDFS_VERSION_SIZE);
            long2buff((*ppServer)->up_time, body_part->up_time);
            long2buff((*ppServer)->stat.last_heart_beat_time,
                    body_part->last_heartbeat_time);
            body_part++;
        }
    }

    stat_header->use_storage_id = (g_use_storage_id ? 1 : 0);
    stat_header->use_trunk_file = (g_if_use_trunk_file ? 1: 0);
    int2buff(body_part - body_start, stat_header->count);
    task->send.ptr->length = (char *)body_part - task->send.ptr->data;
    return 0;
}

static int tracker_deal_server_storage_volumn_stat(struct fast_task_info *task)
{
    VolumnStatFilter filter;
    char is_space_available;
    StorageVolumnStatRespHeader *stat_header;
    StorageVolumnStatRespBodyPart *body_start;
    StorageVolumnStatRespBodyPart *body_part;
	FDFSGroupInfo **ppGroup;
	FDFSGroupInfo **ppGroupEnd;
    int64_t disk_reserved_mb;
    int64_t disk_avail_mb;
    int max_resp_len;
    int result;

	if (task->recv.ptr->length != sizeof(TrackerHeader) +
            sizeof(VolumnStatFilter))
    {
        logError("file: "__FILE__", line: %d, "
                "cmd=%d, client ip: %s, package size "
                PKG_LEN_PRINTF_FORMAT" is not correct, "
                "expect length %d", __LINE__,
                TRACKER_PROTO_CMD_SERVER_STORAGE_CLUSTER_STAT,
                task->client_ip, task->recv.ptr->length -
                (int)sizeof(TrackerHeader),
                (int)sizeof(VolumnStatFilter));
        task->send.ptr->length = sizeof(TrackerHeader);
        return EINVAL;
    }

    max_resp_len = sizeof(TrackerHeader) + sizeof(*stat_header) +
        sizeof(*body_start) * g_groups.count;
	if (SF_CTX->net_buffer_cfg.max_buff_size < max_resp_len)
    {
        logError("file: "__FILE__", line: %d, "
                "cmd=%d, client ip: %s, task buffer size: %d is too small"
                " < %d", __LINE__, TRACKER_PROTO_CMD_SERVER_STORAGE_CLUSTER_STAT,
                task->client_ip, SF_CTX->net_buffer_cfg.max_buff_size, max_resp_len);
        task->send.ptr->length = sizeof(TrackerHeader);
        return EINVAL;
    }
    if (task->send.ptr->size < max_resp_len)
    {
        if ((result=sf_set_task_send_buffer_size(task, max_resp_len)) != 0)
        {
            return result;
        }
    }

    filter = *((VolumnStatFilter *)(task->recv.ptr->data +
                sizeof(TrackerHeader)));
    stat_header = (StorageVolumnStatRespHeader *)(
            task->send.ptr->data + sizeof(TrackerHeader));
    body_start = (StorageVolumnStatRespBodyPart *)(stat_header + 1);
    body_part = body_start;
	ppGroupEnd = g_groups.sorted_groups + g_groups.count;

	for (ppGroup=g_groups.sorted_groups; ppGroup<ppGroupEnd; ppGroup++)
    {
        body_part->is_disk_available = tracker_check_reserved_space(
                *ppGroup) ? 1 : 0;
        if ((filter.filter_by & FDFS_VOLUMN_STAT_FILTER_BY_IS_DISK_AVAILABLE))
        {
            if (body_part->is_disk_available != filter.is_disk_available)
            {
                continue;
            }
        }

        if (g_if_use_trunk_file)
        {
            body_part->is_trunk_available = tracker_check_reserved_space_trunk(
                    *ppGroup) ? 1 : 0;
            if ((filter.filter_by & FDFS_VOLUMN_STAT_FILTER_BY_IS_TRUNK_AVAILABLE))
            {
                if (body_part->is_trunk_available != filter.is_trunk_available)
                {
                    continue;
                }
            }
        }
        else
        {
            body_part->is_trunk_available = 0;
        }

        if ((filter.filter_by & FDFS_VOLUMN_STAT_FILTER_BY_IS_SPACE_AVAILABLE))
        {
            is_space_available = ((body_part->is_disk_available ||
                        body_part->is_trunk_available) ? 1 : 0);
            if (is_space_available != filter.is_space_available)
            {
                continue;
            }
        }

        disk_reserved_mb = calc_reserved_space((*ppGroup)->total_mb);
        strcpy(body_part->group_name, (*ppGroup)->group_name);
        long2buff((*ppGroup)->total_mb, body_part->sz_total_mb);
        long2buff((*ppGroup)->free_mb, body_part->sz_free_mb);
        long2buff(disk_reserved_mb, body_part->sz_reserved_mb);
        if (body_part->is_disk_available)
        {
            disk_avail_mb = (*ppGroup)->free_mb - disk_reserved_mb;
            if (disk_avail_mb < 0)
            {
                disk_avail_mb = 0;
            }
            long2buff(disk_avail_mb, body_part->sz_avail_mb);
        }
        else
        {
            long2buff(0, body_part->sz_avail_mb);
        }
        if (body_part->is_trunk_available)
        {
            long2buff((*ppGroup)->trunk_free_mb, body_part->sz_trunk_free_mb);
        }
        else
        {
            long2buff(0, body_part->sz_trunk_free_mb);
        }
        body_part++;
    }

    stat_header->use_trunk_file = (g_if_use_trunk_file ? 1: 0);
    int2buff(body_part - body_start, stat_header->count);
    task->send.ptr->length = (char *)body_part - task->send.ptr->data;
    return 0;
}

/**
pkg format:
Header
FDFS_GROUP_NAME_MAX_LEN bytes: group_name
remain bytes: filename
**/
static int tracker_deal_service_query_fetch_update(
		struct fast_task_info *pTask, const byte cmd)
{
	char group_name[FDFS_GROUP_NAME_MAX_LEN + 1];
	char *filename;
	char *p;
	FDFSGroupInfo *pGroup;
	FDFSStorageDetail **ppServer;
	FDFSStorageDetail **ppServerEnd;
	FDFSStorageDetail *ppStoreServers[FDFS_MAX_SERVERS_EACH_GROUP];
	int filename_len;
	int server_count;
    int ip_size;
	int nPkgLen;
	int result;

	nPkgLen = pTask->recv.ptr->length - sizeof(TrackerHeader);
	if (nPkgLen < FDFS_GROUP_NAME_MAX_LEN+22)
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd=%d, client ip: %s, package size " \
			PKG_LEN_PRINTF_FORMAT" is not correct, " \
			"expect length > %d", __LINE__, cmd, \
			pTask->client_ip, nPkgLen, \
			FDFS_GROUP_NAME_MAX_LEN+22);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}
	if (nPkgLen >= FDFS_GROUP_NAME_MAX_LEN + FDFS_FILENAME_MAX_SIZE)
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd=%d, client ip: %s, package size " \
			PKG_LEN_PRINTF_FORMAT" is too long, exceeds %d", \
			__LINE__, cmd, pTask->client_ip, nPkgLen, \
			FDFS_GROUP_NAME_MAX_LEN + FDFS_FILENAME_MAX_SIZE);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	pTask->recv.ptr->data[pTask->recv.ptr->length] = '\0';

	memcpy(group_name, pTask->recv.ptr->data + sizeof(TrackerHeader), \
			FDFS_GROUP_NAME_MAX_LEN);
	group_name[FDFS_GROUP_NAME_MAX_LEN] = '\0';
	filename = pTask->recv.ptr->data + sizeof(TrackerHeader)+FDFS_GROUP_NAME_MAX_LEN;
	filename_len = pTask->recv.ptr->length - sizeof(TrackerHeader) - \
			FDFS_GROUP_NAME_MAX_LEN;

	result = tracker_mem_get_storage_by_filename(cmd,
			group_name, filename, filename_len, &pGroup,
			ppStoreServers, &server_count);

	if (result != 0)
	{
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return result;
	}

    if (g_response_ip_addr_size == IPV4_ADDRESS_SIZE)
    {
        ip_size = IPV4_ADDRESS_SIZE;
        pTask->send.ptr->length = sizeof(TrackerHeader) +
            TRACKER_QUERY_STORAGE_FETCH_IPV4_BODY_LEN +
            (server_count - 1) * (ip_size - 1 + FDFS_PROTO_PKG_LEN_SIZE);
    }
    else
    {
        ip_size = IPV6_ADDRESS_SIZE;
        pTask->send.ptr->length = sizeof(TrackerHeader) +
            TRACKER_QUERY_STORAGE_FETCH_IPV6_BODY_LEN +
            (server_count - 1) * (ip_size - 1 + FDFS_PROTO_PKG_LEN_SIZE);
    }

	p  = pTask->send.ptr->data + sizeof(TrackerHeader);
    memset(p, 0, pTask->send.ptr->length - sizeof(TrackerHeader));
	memcpy(p, pGroup->group_name, FDFS_GROUP_NAME_MAX_LEN);
	p += FDFS_GROUP_NAME_MAX_LEN;

    ppServerEnd = ppStoreServers + server_count;
    for (ppServer=ppStoreServers; ppServer<ppServerEnd; ppServer++)
    {
        strcpy(p, fdfs_get_ipaddr_by_peer_ip(&(*ppServer)->
                    ip_addrs, pTask->client_ip));
        p += ip_size - 1;
        long2buff((*ppServer)->storage_port, p);
        p += FDFS_PROTO_PKG_LEN_SIZE;
    }

	return 0;
}

static int tracker_deal_service_query_storage(
		struct fast_task_info *pTask, char cmd)
{
	int expect_pkg_len;
	FDFSGroupInfo *pStoreGroup;
	FDFSGroupInfo **ppFoundGroup;
	FDFSGroupInfo **ppGroup;
	FDFSStorageDetail *pStorageServer;
	char *group_name;
	char *p;
	bool bHaveActiveServer;
	int write_path_index;
	int64_t avg_reserved_mb;

	if (cmd == TRACKER_PROTO_CMD_SERVICE_QUERY_STORE_WITH_GROUP_ONE
	 || cmd == TRACKER_PROTO_CMD_SERVICE_QUERY_STORE_WITH_GROUP_ALL)
	{
		expect_pkg_len = FDFS_GROUP_NAME_MAX_LEN;
	}
	else
	{
		expect_pkg_len = 0;
	}

	if (pTask->recv.ptr->length - sizeof(TrackerHeader) != expect_pkg_len)
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd=%d, client ip: %s, package size " \
			PKG_LEN_PRINTF_FORMAT"is not correct, " \
			"expect length: %d", __LINE__, \
			cmd, pTask->client_ip, \
			pTask->recv.ptr->length - (int)sizeof(TrackerHeader), \
			expect_pkg_len);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	if (g_groups.count == 0)
	{
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return ENOENT;
	}

	if (cmd == TRACKER_PROTO_CMD_SERVICE_QUERY_STORE_WITH_GROUP_ONE
	 || cmd == TRACKER_PROTO_CMD_SERVICE_QUERY_STORE_WITH_GROUP_ALL)
	{
		group_name = pTask->recv.ptr->data + sizeof(TrackerHeader);
		group_name[FDFS_GROUP_NAME_MAX_LEN] = '\0';

		pStoreGroup = tracker_mem_get_group(group_name);
		if (pStoreGroup == NULL)
		{
			logError("file: "__FILE__", line: %d, " \
				"client ip: %s, invalid group name: %s", \
				__LINE__, pTask->client_ip, group_name);
			pTask->send.ptr->length = sizeof(TrackerHeader);
			return ENOENT;
		}

		if (pStoreGroup->writable_storages.count <= 0)
		{
			pTask->send.ptr->length = sizeof(TrackerHeader);
			return ENOENT;
		}

		if (!tracker_check_reserved_space(pStoreGroup))
		{
			if (!(g_if_use_trunk_file &&
				tracker_check_reserved_space_trunk(pStoreGroup)))
			{
				pTask->send.ptr->length = sizeof(TrackerHeader);
				return ENOSPC;
			}
		}
	}
	else if (g_groups.store_lookup == FDFS_STORE_LOOKUP_ROUND_ROBIN ||
            g_groups.store_lookup == FDFS_STORE_LOOKUP_LOAD_BALANCE)
	{
		int write_group_index;

		bHaveActiveServer = false;
		write_group_index = g_groups.current_write_group;
		if (write_group_index >= g_groups.count)
		{
			write_group_index = 0;
		}

		pStoreGroup = NULL;
		ppFoundGroup = g_groups.sorted_groups + write_group_index;
		if ((*ppFoundGroup)->writable_storages.count > 0)
        {
            bHaveActiveServer = true;
            if (tracker_check_reserved_space(*ppFoundGroup))
            {
                pStoreGroup = *ppFoundGroup;
            }
            else if (g_if_use_trunk_file &&
                    g_groups.store_lookup ==
                    FDFS_STORE_LOOKUP_LOAD_BALANCE &&
                    tracker_check_reserved_space_trunk(
                        *ppFoundGroup))
            {
                pStoreGroup = *ppFoundGroup;
            }
        }

		if (pStoreGroup == NULL)
		{
			FDFSGroupInfo **ppGroupEnd;
			ppGroupEnd = g_groups.sorted_groups + g_groups.count;
			for (ppGroup=ppFoundGroup+1; ppGroup<ppGroupEnd; ppGroup++)
            {
                if ((*ppGroup)->writable_storages.count <= 0)
                {
                    continue;
                }

                bHaveActiveServer = true;
                if (tracker_check_reserved_space(*ppGroup))
                {
                    pStoreGroup = *ppGroup;
                    g_groups.current_write_group =
                        ppGroup - g_groups.sorted_groups;
                    break;
                }
            }

			if (pStoreGroup == NULL)
            {
                for (ppGroup=g_groups.sorted_groups;
                        ppGroup<ppFoundGroup; ppGroup++)
                {
                    if ((*ppGroup)->writable_storages.count <= 0)
                    {
                        continue;
                    }

                    bHaveActiveServer = true;
                    if (tracker_check_reserved_space(*ppGroup))
                    {
                        pStoreGroup = *ppGroup;
                        g_groups.current_write_group =
                            ppGroup - g_groups.sorted_groups;
                        break;
                    }
                }
            }

			if (pStoreGroup == NULL)
			{
				if (!bHaveActiveServer)
				{
					pTask->send.ptr->length = sizeof(TrackerHeader);
					return ENOENT;
				}

				if (!g_if_use_trunk_file)
				{
					pTask->send.ptr->length = sizeof(TrackerHeader);
					return ENOSPC;
				}

				for (ppGroup=g_groups.sorted_groups;
						ppGroup<ppGroupEnd; ppGroup++)
				{
					if ((*ppGroup)->writable_storages.count <= 0)
					{
						continue;
					}
					if (tracker_check_reserved_space_trunk(*ppGroup))
					{
						pStoreGroup = *ppGroup;
						g_groups.current_write_group =
						 ppGroup - g_groups.sorted_groups;
						break;
					}
				}

				if (pStoreGroup == NULL)
				{
					pTask->send.ptr->length = sizeof(TrackerHeader);
					return ENOSPC;
				}
			}
		}

		if (g_groups.store_lookup == FDFS_STORE_LOOKUP_ROUND_ROBIN)
		{
			g_groups.current_write_group++;
			if (g_groups.current_write_group >= g_groups.count)
			{
				g_groups.current_write_group = 0;
			}
		}
	}
	else if (g_groups.store_lookup == FDFS_STORE_LOOKUP_SPEC_GROUP)
    {
        pStoreGroup = g_groups.pStoreGroup;
        if (pStoreGroup == NULL || pStoreGroup->writable_storages.count <= 0)
        {
            pTask->send.ptr->length = sizeof(TrackerHeader);
            return ENOENT;
        }

        if (!tracker_check_reserved_space(pStoreGroup))
        {
            if (!(g_if_use_trunk_file &&
                        tracker_check_reserved_space_trunk(pStoreGroup)))
            {
                pTask->send.ptr->length = sizeof(TrackerHeader);
                return ENOSPC;
            }
        }
    }
	else
	{
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	if (pStoreGroup->store_path_count <= 0)
	{
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return ENOENT;
	}

	if (cmd == TRACKER_PROTO_CMD_SERVICE_QUERY_STORE_WITH_GROUP_ONE ||
            cmd == TRACKER_PROTO_CMD_SERVICE_QUERY_STORE_WITHOUT_GROUP_ONE)
	{
		pStorageServer = tracker_get_writable_storage(pStoreGroup);
		if (pStorageServer == NULL)
		{
			pTask->send.ptr->length = sizeof(TrackerHeader);
			return ENOENT;
		}
	}
	else  //query store server list, use the first to check
	{
		pStorageServer = *(pStoreGroup->writable_storages.servers);
	}

	write_path_index = pStorageServer->current_write_path;
	if (write_path_index >= pStoreGroup->store_path_count)
	{
		write_path_index = 0;
	}

	avg_reserved_mb = g_storage_reserved_space.rs.mb /
			  pStoreGroup->store_path_count;
	if (!tracker_check_reserved_space_path(pStorageServer->
		path_total_mbs[write_path_index], pStorageServer->
		path_free_mbs[write_path_index], avg_reserved_mb))
	{
		int i;
        int start;
        int end;
        int index;

		start = (write_path_index + 1) % pStoreGroup->store_path_count;
        end = start + pStoreGroup->store_path_count - 1;
		for (i=start; i<end; i++)
        {
            index = i % pStoreGroup->store_path_count;
            if (tracker_check_reserved_space_path(
                        pStorageServer->path_total_mbs[index],
                        pStorageServer->path_free_mbs[index],
                        avg_reserved_mb))
            {
                pStorageServer->current_write_path = index;
                write_path_index = index;
                break;
            }
        }

		if (i == end)
		{
			if (!g_if_use_trunk_file)
			{
				pTask->send.ptr->length = sizeof(TrackerHeader);
				return ENOSPC;
			}

            start = write_path_index % pStoreGroup->store_path_count;
            end = start + pStoreGroup->store_path_count;
            for (i=start; i<end; i++)
			{
                index = i % pStoreGroup->store_path_count;
                if (tracker_check_reserved_space_path(
                            pStorageServer->path_total_mbs[index],
                            pStorageServer->path_free_mbs[index] +
                            pStoreGroup->trunk_free_mb, avg_reserved_mb))
                {
					pStorageServer->current_write_path = index;
					write_path_index = index;
					break;
				}
			}
            if (i == end)
            {
                pTask->send.ptr->length = sizeof(TrackerHeader);
                return ENOSPC;
            }
        }
	}

	if (g_groups.store_path == FDFS_STORE_PATH_ROUND_ROBIN)
	{
		pStorageServer->current_write_path++;
		if (pStorageServer->current_write_path >=
				pStoreGroup->store_path_count)
		{
			pStorageServer->current_write_path = 0;
		}
	}

	/*
	//printf("pStoreGroup->current_write_server: %d, " \
	"pStoreGroup->writable_storages.count=%d\n", \
	pStoreGroup->current_write_server, \
	pStoreGroup->writable_storages.count);
	*/

	p = pTask->send.ptr->data + sizeof(TrackerHeader);
	memcpy(p, pStoreGroup->group_name, FDFS_GROUP_NAME_MAX_LEN);
	p += FDFS_GROUP_NAME_MAX_LEN;

	if (cmd == TRACKER_PROTO_CMD_SERVICE_QUERY_STORE_WITHOUT_GROUP_ALL
	 || cmd == TRACKER_PROTO_CMD_SERVICE_QUERY_STORE_WITH_GROUP_ALL)
	{
		int active_count;
		FDFSStorageDetail **ppServer;
		FDFSStorageDetail **ppEnd;

		active_count = pStoreGroup->writable_storages.count;
		if (active_count == 0)
		{
			pTask->send.ptr->length = sizeof(TrackerHeader);
			return ENOENT;
		}

        memset(p, 0, active_count * (IPV6_ADDRESS_SIZE +
                    FDFS_PROTO_PKG_LEN_SIZE));
		ppEnd = pStoreGroup->writable_storages.servers + active_count;
		for (ppServer=pStoreGroup->writable_storages.servers;
                ppServer<ppEnd; ppServer++)
		{
			strcpy(p, fdfs_get_ipaddr_by_peer_ip(
                        &(*ppServer)->ip_addrs,
                        pTask->client_ip));
			p += g_response_ip_addr_size - 1;

			long2buff((*ppServer)->storage_port, p);
			p += FDFS_PROTO_PKG_LEN_SIZE;
		}
	}
	else
	{
        memset(p, 0, g_response_ip_addr_size);
		strcpy(p, fdfs_get_ipaddr_by_peer_ip(
                    &pStorageServer->ip_addrs,
                    pTask->client_ip));
		p += g_response_ip_addr_size - 1;

		long2buff(pStorageServer->storage_port, p);
		p += FDFS_PROTO_PKG_LEN_SIZE;
	}

	*p++ = (char)write_path_index;
	pTask->send.ptr->length = p - pTask->send.ptr->data;
	return 0;
}

#define CONVERT_CURRENT_TRUNK_FILE_ID(trunk_file_id) \
    (g_if_use_trunk_file ? trunk_file_id : -1)

static int tracker_deal_server_list_one_group(struct fast_task_info *pTask)
{
	char group_name[FDFS_GROUP_NAME_MAX_LEN + 1];
	FDFSGroupInfo *pGroup;
	TrackerGroupStat *pDest;

	if (pTask->recv.ptr->length - sizeof(TrackerHeader) != FDFS_GROUP_NAME_MAX_LEN)
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd=%d, client ip: %s, package size " \
			PKG_LEN_PRINTF_FORMAT" is not correct, " \
			"expect length: %d", __LINE__, \
			TRACKER_PROTO_CMD_SERVER_LIST_ONE_GROUP, \
			pTask->client_ip, pTask->recv.ptr->length - \
			(int)sizeof(TrackerHeader), FDFS_GROUP_NAME_MAX_LEN);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	memcpy(group_name, pTask->recv.ptr->data + sizeof(TrackerHeader), \
		FDFS_GROUP_NAME_MAX_LEN);
	*(group_name + FDFS_GROUP_NAME_MAX_LEN) = '\0';

	pGroup = tracker_mem_get_group(group_name);
	if (pGroup == NULL)
	{
		logError("file: "__FILE__", line: %d, " \
			"client ip: %s, group name: %s not exist", \
			__LINE__, pTask->client_ip, group_name);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return ENOENT;
	}

	pDest = (TrackerGroupStat *)(pTask->send.ptr->data + sizeof(TrackerHeader));
	memcpy(pDest->group_name, pGroup->group_name, FDFS_GROUP_NAME_MAX_LEN + 1);
	long2buff(pGroup->total_mb, pDest->sz_total_mb);
	long2buff(pGroup->free_mb, pDest->sz_free_mb);
    long2buff(calc_reserved_space(pGroup->total_mb), pDest->sz_reserved_mb);
	long2buff(pGroup->trunk_free_mb, pDest->sz_trunk_free_mb);
	long2buff(pGroup->storage_count, pDest->sz_storage_count);
	long2buff(pGroup->storage_port, pDest->sz_storage_port);
	long2buff(pGroup->readable_storages.count,
            pDest->sz_readable_server_count);
	long2buff(pGroup->writable_storages.count,
            pDest->sz_writable_server_count);
	long2buff(pGroup->current_write_server, 
			pDest->sz_current_write_server);
	long2buff(pGroup->store_path_count, pDest->sz_store_path_count);
	long2buff(pGroup->subdir_count_per_path,
			pDest->sz_subdir_count_per_path);
	long2buff(CONVERT_CURRENT_TRUNK_FILE_ID(
                pGroup->current_trunk_file_id),
			pDest->sz_current_trunk_file_id);
	pTask->send.ptr->length = sizeof(TrackerHeader) + sizeof(TrackerGroupStat);

	return 0;
}

static int tracker_deal_server_list_all_groups(struct fast_task_info *pTask)
{
	FDFSGroupInfo **ppGroup;
	FDFSGroupInfo **ppEnd;
	TrackerGroupStat *groupStats;
	TrackerGroupStat *pDest;
    int result;
    int expect_size;

	if (pTask->recv.ptr->length - sizeof(TrackerHeader) != 0)
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd=%d, client ip: %s, package size " \
			PKG_LEN_PRINTF_FORMAT" is not correct, " \
			"expect length: 0", __LINE__, \
			TRACKER_PROTO_CMD_SERVER_LIST_ALL_GROUPS, \
			pTask->client_ip, pTask->recv.ptr->length - \
			(int)sizeof(TrackerHeader));
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

    expect_size = sizeof(TrackerHeader) + g_groups.count *
        sizeof(TrackerGroupStat);
    if (expect_size > g_sf_global_vars.net_buffer_cfg.min_buff_size)
    {
        if (expect_size <= g_sf_global_vars.net_buffer_cfg.max_buff_size)
        {
            if ((result=free_queue_set_send_buffer_size(pTask, expect_size)) != 0)
            {
                pTask->send.ptr->length = sizeof(TrackerHeader);
                return result;
            }
        }
        else
        {
            logError("file: "__FILE__", line: %d, "
                    "cmd=%d, client ip: %s, "
                    "expect buffer size: %d > max_buff_size: %d, "
                    "you should increase max_buff_size in tracker.conf",
                    __LINE__, TRACKER_PROTO_CMD_SERVER_LIST_ALL_GROUPS,
                    pTask->client_ip, expect_size,
                    g_sf_global_vars.net_buffer_cfg.max_buff_size);
            pTask->send.ptr->length = sizeof(TrackerHeader);
            return ENOSPC;
        }
    }

	groupStats = (TrackerGroupStat *)(pTask->send.ptr->data +
            sizeof(TrackerHeader));
	pDest = groupStats;
	ppEnd = g_groups.sorted_groups + g_groups.count;
	for (ppGroup=g_groups.sorted_groups; ppGroup<ppEnd; ppGroup++)
	{
		memcpy(pDest->group_name, (*ppGroup)->group_name,
				FDFS_GROUP_NAME_MAX_LEN + 1);
		long2buff((*ppGroup)->total_mb, pDest->sz_total_mb);
		long2buff((*ppGroup)->free_mb, pDest->sz_free_mb);
        long2buff(calc_reserved_space((*ppGroup)->total_mb),
                pDest->sz_reserved_mb);
		long2buff((*ppGroup)->trunk_free_mb, pDest->sz_trunk_free_mb);
		long2buff((*ppGroup)->storage_count, pDest->sz_storage_count);
		long2buff((*ppGroup)->storage_port,
				pDest->sz_storage_port);
		long2buff((*ppGroup)->readable_storages.count,
				pDest->sz_readable_server_count);
		long2buff((*ppGroup)->writable_storages.count,
				pDest->sz_writable_server_count);
		long2buff((*ppGroup)->current_write_server,
				pDest->sz_current_write_server);
		long2buff((*ppGroup)->store_path_count,
				pDest->sz_store_path_count);
		long2buff((*ppGroup)->subdir_count_per_path,
				pDest->sz_subdir_count_per_path);
		long2buff(CONVERT_CURRENT_TRUNK_FILE_ID(
                    (*ppGroup)->current_trunk_file_id),
                pDest->sz_current_trunk_file_id);
		pDest++;
	}

	pTask->send.ptr->length = sizeof(TrackerHeader) +
        (pDest - groupStats) * sizeof(TrackerGroupStat);
	return 0;
}

static int tracker_deal_storage_sync_src_req(struct fast_task_info *pTask)
{
	char group_name[FDFS_GROUP_NAME_MAX_LEN + 1];
	FDFSGroupInfo *pGroup;
	char *dest_storage_id;
	FDFSStorageDetail *pDestStorage;

	if (pTask->recv.ptr->length - sizeof(TrackerHeader) != \
			FDFS_GROUP_NAME_MAX_LEN + FDFS_STORAGE_ID_MAX_SIZE)
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd=%d, client ip: %s, package size " \
			PKG_LEN_PRINTF_FORMAT" is not correct, " \
			"expect length: %d", __LINE__, \
			TRACKER_PROTO_CMD_STORAGE_SYNC_SRC_REQ, \
			pTask->client_ip, pTask->recv.ptr->length - \
			(int)sizeof(TrackerHeader), \
			FDFS_GROUP_NAME_MAX_LEN + FDFS_STORAGE_ID_MAX_SIZE);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	memcpy(group_name, pTask->recv.ptr->data + sizeof(TrackerHeader),
			FDFS_GROUP_NAME_MAX_LEN);
	*(group_name + FDFS_GROUP_NAME_MAX_LEN) = '\0';
	pGroup = tracker_mem_get_group(group_name);
	if (pGroup == NULL)
	{
		logError("file: "__FILE__", line: %d, " \
			"client ip: %s, invalid group_name: %s", \
			__LINE__, pTask->client_ip, group_name);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return ENOENT;
	}

	dest_storage_id = pTask->recv.ptr->data + sizeof(TrackerHeader) + \
			FDFS_GROUP_NAME_MAX_LEN;
	dest_storage_id[FDFS_STORAGE_ID_MAX_SIZE - 1] = '\0';
	pDestStorage = tracker_mem_get_storage(pGroup, dest_storage_id);
	if (pDestStorage == NULL)
	{
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return ENOENT;
	}

	if (pDestStorage->status == FDFS_STORAGE_STATUS_INIT || \
		pDestStorage->status == FDFS_STORAGE_STATUS_DELETED || \
		pDestStorage->status == FDFS_STORAGE_STATUS_IP_CHANGED)
	{
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return ENOENT;
	}

	pTask->send.ptr->length = sizeof(TrackerHeader);
	if (pDestStorage->psync_src_server != NULL)
	{
		if (pDestStorage->psync_src_server->status == \
				FDFS_STORAGE_STATUS_OFFLINE \
			|| pDestStorage->psync_src_server->status == \
				FDFS_STORAGE_STATUS_ONLINE \
			|| pDestStorage->psync_src_server->status == \
				FDFS_STORAGE_STATUS_ACTIVE \
			|| pDestStorage->psync_src_server->status == \
				FDFS_STORAGE_STATUS_RECOVERY)
		{
			TrackerStorageSyncReqBody *pBody;
			pBody = (TrackerStorageSyncReqBody *)(pTask->send.ptr->data +
						sizeof(TrackerHeader));
			strcpy(pBody->src_id, pDestStorage->psync_src_server->id);
			long2buff(pDestStorage->sync_until_timestamp,
					pBody->until_timestamp);
			pTask->send.ptr->length += sizeof(TrackerStorageSyncReqBody);
		}
		else
		{
			pDestStorage->psync_src_server = NULL;
			tracker_save_storages();
		}
	}

	return 0;
}

static int tracker_deal_storage_sync_dest_req(struct fast_task_info *pTask)
{
	TrackerStorageSyncReqBody *pBody;
	FDFSStorageDetail *pSrcStorage;
	FDFSStorageDetail **ppServer;
	FDFSStorageDetail **ppServerEnd;
	int sync_until_timestamp;
	int source_count;
	TrackerClientInfo *pClientInfo;
	
	pClientInfo = (TrackerClientInfo *)pTask->arg;

	pSrcStorage = NULL;
	sync_until_timestamp = (int)g_current_time;

	do
	{
	if (pTask->recv.ptr->length - sizeof(TrackerHeader) != 0)
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd=%d, client ip: %s, package size " \
			PKG_LEN_PRINTF_FORMAT" is not correct, " \
			"expect length: 0", \
			__LINE__, TRACKER_PROTO_CMD_STORAGE_SYNC_DEST_REQ, \
			pTask->client_ip, pTask->recv.ptr->length - \
			(int)sizeof(TrackerHeader));
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	if (pClientInfo->pGroup->storage_count <= 1)
	{
		break;
	}

	source_count = 0;
	ppServerEnd = pClientInfo->pGroup->all_servers + \
		      pClientInfo->pGroup->storage_count;
	for (ppServer=pClientInfo->pGroup->all_servers; \
			ppServer<ppServerEnd; ppServer++)
	{
		if (strcmp((*ppServer)->id, pClientInfo->pStorage->id) == 0)
		{
			continue;
		}

		if ((*ppServer)->status ==FDFS_STORAGE_STATUS_OFFLINE 
			|| (*ppServer)->status == FDFS_STORAGE_STATUS_ONLINE
			|| (*ppServer)->status == FDFS_STORAGE_STATUS_ACTIVE)
		{
			source_count++;
		}
	}
	if (source_count == 0)
	{
		break;
	}

	pSrcStorage = tracker_get_group_sync_src_server( \
			pClientInfo->pGroup, pClientInfo->pStorage);
	if (pSrcStorage == NULL)
	{
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return ENOENT;
	}

	pBody = (TrackerStorageSyncReqBody *)(pTask->send.
            ptr->data + sizeof(TrackerHeader));
	strcpy(pBody->src_id, pSrcStorage->id);
	long2buff(sync_until_timestamp, pBody->until_timestamp);

	} while (0);

	if (pSrcStorage == NULL)
	{
		pClientInfo->pStorage->status = FDFS_STORAGE_STATUS_ONLINE;
		pClientInfo->pGroup->chg_count++;
		tracker_save_storages();

		pTask->send.ptr->length = sizeof(TrackerHeader);
		return 0;
	}

	pClientInfo->pStorage->psync_src_server = pSrcStorage;
	pClientInfo->pStorage->sync_until_timestamp = sync_until_timestamp;
	pClientInfo->pStorage->status = FDFS_STORAGE_STATUS_WAIT_SYNC;
	pClientInfo->pGroup->chg_count++;

	tracker_save_storages();

	pTask->send.ptr->length = sizeof(TrackerHeader)+sizeof(TrackerStorageSyncReqBody);
	return 0;
}

static int tracker_deal_storage_sync_dest_query(struct fast_task_info *pTask)
{
	FDFSStorageDetail *pSrcStorage;
	TrackerClientInfo *pClientInfo;
	
	pClientInfo = (TrackerClientInfo *)pTask->arg;

	if (pTask->recv.ptr->length - sizeof(TrackerHeader) != 0)
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd=%d, client ip: %s, package size " \
			PKG_LEN_PRINTF_FORMAT" is not correct, " \
			"expect length: 0", \
			__LINE__, TRACKER_PROTO_CMD_STORAGE_SYNC_DEST_QUERY, \
			pTask->client_ip, pTask->recv.ptr->length - \
			(int)sizeof(TrackerHeader));
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	pTask->send.ptr->length = sizeof(TrackerHeader);
	pSrcStorage = pClientInfo->pStorage->psync_src_server;
	if (pSrcStorage != NULL)
	{
		TrackerStorageSyncReqBody *pBody;
		pBody = (TrackerStorageSyncReqBody *)(pTask->
                send.ptr->data + sizeof(TrackerHeader));
		strcpy(pBody->src_id, pSrcStorage->id);

		long2buff(pClientInfo->pStorage->sync_until_timestamp,
				pBody->until_timestamp);
		pTask->send.ptr->length += sizeof(TrackerStorageSyncReqBody);
	}


	return 0;
}

static void tracker_find_max_free_space_group()
{
	FDFSGroupInfo **ppGroup;
	FDFSGroupInfo **ppGroupEnd;
	FDFSGroupInfo **ppMaxGroup;
	int result;

	if (g_groups.store_lookup != FDFS_STORE_LOOKUP_LOAD_BALANCE)
	{
		return;
	}

	if ((result=pthread_mutex_lock(&lb_thread_lock)) != 0)
	{
		logError("file: "__FILE__", line: %d, " \
			"call pthread_mutex_lock fail, " \
			"errno: %d, error info: %s", \
			__LINE__, result, STRERROR(result));
	}

	ppMaxGroup = NULL;
	ppGroupEnd = g_groups.sorted_groups + g_groups.count;
	for (ppGroup=g_groups.sorted_groups;
		ppGroup<ppGroupEnd; ppGroup++)
	{
		if ((*ppGroup)->writable_storages.count > 0)
		{
			if (ppMaxGroup == NULL)
			{
				ppMaxGroup = ppGroup;
			}
			else if ((*ppGroup)->free_mb > (*ppMaxGroup)->free_mb)
			{
				ppMaxGroup = ppGroup;
			}
		}
	}

	if (ppMaxGroup == NULL)
	{
		pthread_mutex_unlock(&lb_thread_lock);
		return;
	}

	if (tracker_check_reserved_space(*ppMaxGroup)
		|| !g_if_use_trunk_file)
    {
        g_groups.current_write_group =
            ppMaxGroup - g_groups.sorted_groups;
        pthread_mutex_unlock(&lb_thread_lock);
        return;
    }

	ppMaxGroup = NULL;
	for (ppGroup=g_groups.sorted_groups;
		ppGroup<ppGroupEnd; ppGroup++)
	{
		if ((*ppGroup)->writable_storages.count > 0)
		{
			if (ppMaxGroup == NULL)
			{
				ppMaxGroup = ppGroup;
			}
			else if ((*ppGroup)->trunk_free_mb >
				(*ppMaxGroup)->trunk_free_mb)
			{
				ppMaxGroup = ppGroup;
			}
		}
	}

	if (ppMaxGroup != NULL)
    {
        g_groups.current_write_group = ppMaxGroup - g_groups.sorted_groups;
    }

	pthread_mutex_unlock(&lb_thread_lock);
}

static void tracker_find_min_free_space(FDFSGroupInfo *pGroup)
{
	FDFSStorageDetail **ppServerEnd;
	FDFSStorageDetail **ppServer;

	if (pGroup->writable_storages.count <= 0)
	{
		return;
	}

	pGroup->total_mb = (*(pGroup->writable_storages.servers))->total_mb;
	pGroup->free_mb = (*(pGroup->writable_storages.servers))->free_mb;
	ppServerEnd = pGroup->writable_storages.servers +
        pGroup->writable_storages.count;
	for (ppServer=pGroup->writable_storages.servers+1;
		ppServer<ppServerEnd; ppServer++)
    {
        if ((*ppServer)->free_mb < pGroup->free_mb)
        {
            pGroup->total_mb = (*ppServer)->total_mb;
            pGroup->free_mb = (*ppServer)->free_mb;
        }
    }
}

static int tracker_deal_storage_sync_report(struct fast_task_info *pTask)
{
	char *p;
	char *pEnd;
	char *src_id;
	int status;
	int sync_timestamp;
	int src_index;
	int dest_index;
	int nPkgLen;
	FDFSStorageDetail *pSrcStorage;
	TrackerClientInfo *pClientInfo;
	
	pClientInfo = (TrackerClientInfo *)pTask->arg;

	nPkgLen = pTask->recv.ptr->length - sizeof(TrackerHeader);
	if (nPkgLen <= 0 || nPkgLen % (FDFS_STORAGE_ID_MAX_SIZE + 4) != 0)
	{
		logError("file: "__FILE__", line: %d, "
			"cmd=%d, client ip: %s, package size "
			PKG_LEN_PRINTF_FORMAT" is not correct",
			__LINE__, TRACKER_PROTO_CMD_STORAGE_SYNC_REPORT,
			pTask->client_ip, nPkgLen);

		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	do
	{
	dest_index = tracker_mem_get_storage_index(pClientInfo->pGroup,
			pClientInfo->pStorage);
	if (dest_index < 0 || dest_index >= pClientInfo->pGroup->storage_count)
	{
		status = 0;
		break;
	}

	if (g_groups.store_server == FDFS_STORE_SERVER_ROUND_ROBIN)
	{
		int min_synced_timestamp;

		min_synced_timestamp = 0;
		pEnd = pTask->recv.ptr->data + pTask->recv.ptr->length;
		for (p=pTask->recv.ptr->data + sizeof(TrackerHeader); p<pEnd;
			p += (FDFS_STORAGE_ID_MAX_SIZE + 4))
		{
			sync_timestamp = buff2int(p + FDFS_STORAGE_ID_MAX_SIZE);
			if (sync_timestamp <= 0)
			{
				continue;
			}

			src_id = p;
			*(src_id + (FDFS_STORAGE_ID_MAX_SIZE - 1)) = '\0';
			pSrcStorage = tracker_mem_get_storage(
					pClientInfo->pGroup, src_id);
			if (pSrcStorage == NULL)
			{
				continue;
			}
			if (pSrcStorage->status != FDFS_STORAGE_STATUS_ACTIVE)
			{
				continue;
			}

			src_index = tracker_mem_get_storage_index(
					pClientInfo->pGroup, pSrcStorage);
			if (src_index == dest_index || src_index < 0 ||
					src_index >= pClientInfo->pGroup->storage_count)
			{
				continue;
			}

			pClientInfo->pGroup->last_sync_timestamps
				[src_index][dest_index] = sync_timestamp;
			if (min_synced_timestamp == 0)
			{
				min_synced_timestamp = sync_timestamp;
			}
			else if (sync_timestamp < min_synced_timestamp)
			{
				min_synced_timestamp = sync_timestamp;
			}
		}

		if (min_synced_timestamp > 0)
        {
            pClientInfo->pStorage->stat.last_synced_timestamp =
                min_synced_timestamp;
        }
	}
	else
	{
		int max_synced_timestamp;

		max_synced_timestamp = pClientInfo->pStorage->stat.
				       last_synced_timestamp;
		pEnd = pTask->recv.ptr->data + pTask->recv.ptr->length;
		for (p=pTask->recv.ptr->data + sizeof(TrackerHeader); p<pEnd;
			p += (FDFS_STORAGE_ID_MAX_SIZE + 4))
		{
			sync_timestamp = buff2int(p + FDFS_STORAGE_ID_MAX_SIZE);
			if (sync_timestamp <= 0)
			{
				continue;
			}

			src_id = p;
			*(src_id + (FDFS_STORAGE_ID_MAX_SIZE - 1)) = '\0';
			pSrcStorage = tracker_mem_get_storage(
					pClientInfo->pGroup, src_id);
			if (pSrcStorage == NULL)
			{
				continue;
			}
			if (pSrcStorage->status != FDFS_STORAGE_STATUS_ACTIVE)
			{
				continue;
			}

			src_index = tracker_mem_get_storage_index(
					pClientInfo->pGroup, pSrcStorage);
			if (src_index == dest_index || src_index < 0 ||
					src_index >= pClientInfo->pGroup->storage_count)
			{
				continue;
			}

			pClientInfo->pGroup->last_sync_timestamps
                [src_index][dest_index] = sync_timestamp;
			if (sync_timestamp > max_synced_timestamp)
			{
				max_synced_timestamp = sync_timestamp;
			}
		}

		pClientInfo->pStorage->stat.last_synced_timestamp =
            max_synced_timestamp;
	}

	if (++g_storage_sync_time_chg_count % TRACKER_SYNC_TO_FILE_FREQ == 0)
	{
		status = tracker_save_sync_timestamps();
	}
	else
	{
		status = 0;
	}
	} while (0);

	return tracker_check_and_sync(pTask, status);
}

static int tracker_deal_storage_df_report(struct fast_task_info *pTask)
{
	int nPkgLen;
	int i;
	TrackerStatReportReqBody *pStatBuff;
	int64_t *path_total_mbs;
	int64_t *path_free_mbs;
	int64_t old_free_mb;
	TrackerClientInfo *pClientInfo;
	
	pClientInfo = (TrackerClientInfo *)pTask->arg;
	if (pClientInfo->pGroup == NULL || pClientInfo->pStorage == NULL)
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd=%d, client ip: %s, not join in!", \
			__LINE__, TRACKER_PROTO_CMD_STORAGE_REPORT_DISK_USAGE, \
			pTask->client_ip);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	nPkgLen = pTask->recv.ptr->length - sizeof(TrackerHeader);
	if (nPkgLen != sizeof(TrackerStatReportReqBody) * \
			pClientInfo->pGroup->store_path_count)
	{
		logError("file: "__FILE__", line: %d, " \
			"cmd=%d, client ip: %s, package size " \
			PKG_LEN_PRINTF_FORMAT" is not correct, " \
			"expect length: %d", __LINE__, \
			TRACKER_PROTO_CMD_STORAGE_REPORT_DISK_USAGE, \
			pTask->client_ip, nPkgLen, \
			(int)sizeof(TrackerStatReportReqBody) * \
			pClientInfo->pGroup->store_path_count);
		pTask->send.ptr->length = sizeof(TrackerHeader);
		return EINVAL;
	}

	old_free_mb = pClientInfo->pStorage->free_mb;
	path_total_mbs = pClientInfo->pStorage->path_total_mbs;
	path_free_mbs = pClientInfo->pStorage->path_free_mbs;
	pClientInfo->pStorage->total_mb = 0;
	pClientInfo->pStorage->free_mb = 0;

	pStatBuff = (TrackerStatReportReqBody *)(pTask->recv.ptr->data +
            sizeof(TrackerHeader));
	for (i=0; i<pClientInfo->pGroup->store_path_count; i++)
	{
		path_total_mbs[i] = buff2long(pStatBuff->sz_total_mb);
		path_free_mbs[i] = buff2long(pStatBuff->sz_free_mb);

		pClientInfo->pStorage->total_mb += path_total_mbs[i];
		pClientInfo->pStorage->free_mb += path_free_mbs[i];

		if (g_groups.store_path == FDFS_STORE_PATH_LOAD_BALANCE
				&& path_free_mbs[i] > path_free_mbs[ \
				pClientInfo->pStorage->current_write_path])
		{
			pClientInfo->pStorage->current_write_path = i;
		}

		pStatBuff++;
	}

	if ((pClientInfo->pGroup->free_mb == 0) ||
		(pClientInfo->pStorage->free_mb < pClientInfo->pGroup->free_mb))
	{
		pClientInfo->pGroup->total_mb = pClientInfo->pStorage->total_mb;
		pClientInfo->pGroup->free_mb = pClientInfo->pStorage->free_mb;
	}
	else if (pClientInfo->pStorage->free_mb > old_free_mb)
	{
		tracker_find_min_free_space(pClientInfo->pGroup);
	}

	tracker_find_max_free_space_group();

	/*
	//logInfo("storage: %s:%u, total_mb=%dMB, free_mb=%dMB\n", \
		pClientInfo->pStorage->ip_addr, \
		pClientInfo->pGroup->storage_port, \
		pClientInfo->pStorage->total_mb, \
		pClientInfo->pStorage->free_mb);
	*/

	tracker_mem_active_store_server(pClientInfo->pGroup,
				pClientInfo->pStorage);

	return tracker_check_and_sync(pTask, 0);
}

static int tracker_deal_storage_beat(struct fast_task_info *pTask)
{
	int nPkgLen;
	int status;
	FDFSStorageStatBuff *pStatBuff;
	FDFSStorageStat *pStat;
	TrackerClientInfo *pClientInfo;
	
	pClientInfo = (TrackerClientInfo *)pTask->arg;

	do 
	{
		nPkgLen = pTask->recv.ptr->length - sizeof(TrackerHeader);
		if (nPkgLen == 0)
		{
			status = 0;
			break;
		}

		if (nPkgLen != sizeof(FDFSStorageStatBuff))
		{
			logError("file: "__FILE__", line: %d, " \
				"cmd=%d, client ip: %s, package size " \
				PKG_LEN_PRINTF_FORMAT" is not correct, " \
				"expect length: 0 or %d", __LINE__, \
				TRACKER_PROTO_CMD_STORAGE_BEAT, \
				pTask->client_ip, nPkgLen, 
				(int)sizeof(FDFSStorageStatBuff));
			status = EINVAL;
			break;
		}

		pStatBuff = (FDFSStorageStatBuff *)(pTask->recv.ptr->data +
					sizeof(TrackerHeader));
		pStat = &(pClientInfo->pStorage->stat);

		pStat->connection.alloc_count = \
			buff2int(pStatBuff->connection.sz_alloc_count);
		pStat->connection.current_count = \
			buff2int(pStatBuff->connection.sz_current_count);
		pStat->connection.max_count = \
			buff2int(pStatBuff->connection.sz_max_count);

		pStat->total_upload_count = \
			buff2long(pStatBuff->sz_total_upload_count);
		pStat->success_upload_count = \
			buff2long(pStatBuff->sz_success_upload_count);
		pStat->total_append_count = \
			buff2long(pStatBuff->sz_total_append_count);
		pStat->success_append_count = \
			buff2long(pStatBuff->sz_success_append_count);
		pStat->total_modify_count = \
			buff2long(pStatBuff->sz_total_modify_count);
		pStat->success_modify_count = \
			buff2long(pStatBuff->sz_success_modify_count);
		pStat->total_truncate_count = \
			buff2long(pStatBuff->sz_total_truncate_count);
		pStat->success_truncate_count = \
			buff2long(pStatBuff->sz_success_truncate_count);
		pStat->total_download_count = \
			buff2long(pStatBuff->sz_total_download_count);
		pStat->success_download_count = \
			buff2long(pStatBuff->sz_success_download_count);
		pStat->total_set_meta_count = \
			buff2long(pStatBuff->sz_total_set_meta_count);
		pStat->success_set_meta_count = \
			buff2long(pStatBuff->sz_success_set_meta_count);
		pStat->total_delete_count = \
			buff2long(pStatBuff->sz_total_delete_count);
		pStat->success_delete_count = \
			buff2long(pStatBuff->sz_success_delete_count);
		pStat->total_get_meta_count = \
			buff2long(pStatBuff->sz_total_get_meta_count);
		pStat->success_get_meta_count = \
			buff2long(pStatBuff->sz_success_get_meta_count);
		pStat->last_source_update = \
			buff2long(pStatBuff->sz_last_source_update);
		pStat->last_sync_update = \
			buff2long(pStatBuff->sz_last_sync_update);
		pStat->total_create_link_count = \
			buff2long(pStatBuff->sz_total_create_link_count);
		pStat->success_create_link_count = \
			buff2long(pStatBuff->sz_success_create_link_count);
		pStat->total_delete_link_count = \
			buff2long(pStatBuff->sz_total_delete_link_count);
		pStat->success_delete_link_count = \
			buff2long(pStatBuff->sz_success_delete_link_count);
		pStat->total_upload_bytes = \
			buff2long(pStatBuff->sz_total_upload_bytes);
		pStat->success_upload_bytes = \
			buff2long(pStatBuff->sz_success_upload_bytes);
		pStat->total_append_bytes = \
			buff2long(pStatBuff->sz_total_append_bytes);
		pStat->success_append_bytes = \
			buff2long(pStatBuff->sz_success_append_bytes);
		pStat->total_modify_bytes = \
			buff2long(pStatBuff->sz_total_modify_bytes);
		pStat->success_modify_bytes = \
			buff2long(pStatBuff->sz_success_modify_bytes);
		pStat->total_download_bytes = \
			buff2long(pStatBuff->sz_total_download_bytes);
		pStat->success_download_bytes = \
			buff2long(pStatBuff->sz_success_download_bytes);
		pStat->total_sync_in_bytes = \
			buff2long(pStatBuff->sz_total_sync_in_bytes);
		pStat->success_sync_in_bytes = \
			buff2long(pStatBuff->sz_success_sync_in_bytes);
		pStat->total_sync_out_bytes = \
			buff2long(pStatBuff->sz_total_sync_out_bytes);
		pStat->success_sync_out_bytes = \
			buff2long(pStatBuff->sz_success_sync_out_bytes);
		pStat->total_file_open_count = \
			buff2long(pStatBuff->sz_total_file_open_count);
		pStat->success_file_open_count = \
			buff2long(pStatBuff->sz_success_file_open_count);
		pStat->total_file_read_count = \
			buff2long(pStatBuff->sz_total_file_read_count);
		pStat->success_file_read_count = \
			buff2long(pStatBuff->sz_success_file_read_count);
		pStat->total_file_write_count = \
			buff2long(pStatBuff->sz_total_file_write_count);
		pStat->success_file_write_count = \
			buff2long(pStatBuff->sz_success_file_write_count);

		if (++g_storage_stat_chg_count % TRACKER_SYNC_TO_FILE_FREQ == 0)
		{
			status = tracker_save_storages();
		}
		else
		{
			status = 0;
		}

		//printf("g_storage_stat_chg_count=%d\n", g_storage_stat_chg_count);

	} while (0);

	if (status == 0)
	{
		tracker_mem_active_store_server(pClientInfo->pGroup,
				pClientInfo->pStorage);
		pClientInfo->pStorage->stat.last_heart_beat_time = g_current_time;

	}

	//printf("deal heart beat, status=%d\n", status);
	return tracker_check_and_sync(pTask, status);
}

#define TRACKER_CHECK_LOGINED(pTask) \
	if (((TrackerClientInfo *)pTask->arg)->pGroup == NULL || \
		((TrackerClientInfo *)pTask->arg)->pStorage == NULL) \
	{ \
		pTask->send.ptr->length = sizeof(TrackerHeader); \
		result = EACCES; \
		break; \
	} \


static int tracker_deal_task(struct fast_task_info *pTask, const int stage)
{
	TrackerHeader *pHeader;
	int result;

	pHeader = (TrackerHeader *)pTask->recv.ptr->data;
	switch(pHeader->cmd)
	{
		case TRACKER_PROTO_CMD_STORAGE_BEAT:
			TRACKER_CHECK_LOGINED(pTask)
			result = tracker_deal_storage_beat(pTask);
			break;
		case TRACKER_PROTO_CMD_STORAGE_SYNC_REPORT:
			TRACKER_CHECK_LOGINED(pTask)
			result = tracker_deal_storage_sync_report(pTask);
			break;
		case TRACKER_PROTO_CMD_STORAGE_REPORT_DISK_USAGE:
			TRACKER_CHECK_LOGINED(pTask)
			result = tracker_deal_storage_df_report(pTask);
			break;
        case TRACKER_PROTO_CMD_STORAGE_FETCH_SYNC_KEY:
			result = tracker_deal_storage_fetch_sync_key(pTask);
			break;
		case TRACKER_PROTO_CMD_STORAGE_JOIN:
			result = tracker_deal_storage_join(pTask);
			break;
		case TRACKER_PROTO_CMD_STORAGE_REPORT_STATUS:
			result = tracker_deal_storage_report_status(pTask);
			break;
		case TRACKER_PROTO_CMD_STORAGE_CHANGE_STATUS:
			TRACKER_CHECK_LOGINED(pTask)
			result = tracker_deal_storage_change_status(pTask);
			break;
		case TRACKER_PROTO_CMD_STORAGE_GET_STATUS:
			result = tracker_deal_server_get_storage_status(pTask);
			break;
		case TRACKER_PROTO_CMD_STORAGE_GET_SERVER_ID:
			result = tracker_deal_get_storage_id(pTask);
			break;
		case TRACKER_PROTO_CMD_STORAGE_GET_MY_IP:
			result = tracker_deal_get_my_ip(pTask);
			break;
		case TRACKER_PROTO_CMD_STORAGE_GET_GROUP_NAME:
			result = tracker_deal_get_storage_group_name(pTask);
			break;
		case TRACKER_PROTO_CMD_STORAGE_FETCH_STORAGE_IDS:
			result = tracker_deal_fetch_storage_ids(pTask);
			break;
		case TRACKER_PROTO_CMD_STORAGE_REPLICA_CHG:
			TRACKER_CHECK_LOGINED(pTask)
			result = tracker_deal_storage_replica_chg(pTask);
			break;
		case TRACKER_PROTO_CMD_SERVICE_QUERY_FETCH_ONE:
			result = tracker_deal_service_query_fetch_update(
					pTask, pHeader->cmd);
			break;
		case TRACKER_PROTO_CMD_SERVICE_QUERY_UPDATE:
			result = tracker_deal_service_query_fetch_update(
					pTask, pHeader->cmd);
			break;
		case TRACKER_PROTO_CMD_SERVICE_QUERY_FETCH_ALL:
			result = tracker_deal_service_query_fetch_update(
					pTask, pHeader->cmd);
			break;
		case TRACKER_PROTO_CMD_SERVICE_QUERY_STORE_WITHOUT_GROUP_ONE:
			result = tracker_deal_service_query_storage(
					pTask, pHeader->cmd);
			break;
		case TRACKER_PROTO_CMD_SERVICE_QUERY_STORE_WITH_GROUP_ONE:
			result = tracker_deal_service_query_storage(
					pTask, pHeader->cmd);
			break;
		case TRACKER_PROTO_CMD_SERVICE_QUERY_STORE_WITHOUT_GROUP_ALL:
			result = tracker_deal_service_query_storage(
					pTask, pHeader->cmd);
			break;
		case TRACKER_PROTO_CMD_SERVICE_QUERY_STORE_WITH_GROUP_ALL:
			result = tracker_deal_service_query_storage(
					pTask, pHeader->cmd);
			break;
		case TRACKER_PROTO_CMD_SERVER_LIST_ONE_GROUP:
			result = tracker_deal_server_list_one_group(pTask);
			break;
		case TRACKER_PROTO_CMD_SERVER_LIST_ALL_GROUPS:
			result = tracker_deal_server_list_all_groups(pTask);
			break;
		case TRACKER_PROTO_CMD_SERVER_LIST_STORAGE:
			result = tracker_deal_server_list_group_storages(pTask);
			break;
        case TRACKER_PROTO_CMD_SERVER_GET_LEADER:
			result = tracker_deal_server_get_leader(pTask);
			break;
        case TRACKER_PROTO_CMD_SERVER_TRACKER_CLUSTER_STAT:
			result = tracker_deal_server_tracker_cluster_stat(pTask);
			break;
        case TRACKER_PROTO_CMD_SERVER_STORAGE_CLUSTER_STAT:
			result = tracker_deal_server_storage_cluster_stat(pTask);
			break;
        case TRACKER_PROTO_CMD_SERVER_STORAGE_VOLUMN_STAT:
			result = tracker_deal_server_storage_volumn_stat(pTask);
			break;
		case TRACKER_PROTO_CMD_STORAGE_SYNC_SRC_REQ:
			result = tracker_deal_storage_sync_src_req(pTask);
			break;
		case TRACKER_PROTO_CMD_STORAGE_SYNC_DEST_REQ:
			TRACKER_CHECK_LOGINED(pTask)
			result = tracker_deal_storage_sync_dest_req(pTask);
			break;
		case TRACKER_PROTO_CMD_STORAGE_SYNC_NOTIFY:
			TRACKER_CHECK_LOGINED(pTask)
			result = tracker_deal_storage_sync_notify(pTask);
			break;
		case TRACKER_PROTO_CMD_STORAGE_SYNC_DEST_QUERY:
			result = tracker_deal_storage_sync_dest_query(pTask);
			break;
		case TRACKER_PROTO_CMD_SERVER_DELETE_GROUP:
            if ((result=check_tracker_server_ip(pTask, pHeader->cmd)) == 0)
            {
                result = tracker_deal_server_delete_group(pTask);
            }
			break;
		case TRACKER_PROTO_CMD_SERVER_DELETE_STORAGE:
            if ((result=check_tracker_server_ip(pTask, pHeader->cmd)) == 0)
            {
                result = tracker_deal_server_delete_storage(pTask);
            }
			break;
		case TRACKER_PROTO_CMD_SERVER_SET_TRUNK_SERVER:
            if ((result=check_tracker_server_ip(pTask, pHeader->cmd)) == 0)
            {
                result = tracker_deal_server_set_trunk_server(pTask);
            }
			break;
		case TRACKER_PROTO_CMD_STORAGE_REPORT_IP_CHANGED:
			result = tracker_deal_storage_report_ip_changed(pTask);
			break;
		case TRACKER_PROTO_CMD_STORAGE_CHANGELOG_REQ:
			result = tracker_deal_changelog_req(pTask);
			break;
		case TRACKER_PROTO_CMD_STORAGE_PARAMETER_REQ:
			result = tracker_deal_parameter_req(pTask);
			break;
		case FDFS_PROTO_CMD_QUIT:
			task_finish_clean_up(pTask);
			return 0;
		case FDFS_PROTO_CMD_ACTIVE_TEST:
			result = tracker_deal_active_test(pTask);
			break;
		case TRACKER_PROTO_CMD_TRACKER_GET_STATUS:
			result = tracker_deal_get_tracker_status(pTask);
			break;
		case TRACKER_PROTO_CMD_TRACKER_GET_SYS_FILES_START:
			result = tracker_deal_get_sys_files_start(pTask);
			break;
		case TRACKER_PROTO_CMD_TRACKER_GET_ONE_SYS_FILE:
			result = tracker_deal_get_one_sys_file(pTask);
			break;
		case TRACKER_PROTO_CMD_TRACKER_GET_SYS_FILES_END:
			result = tracker_deal_get_sys_files_end(pTask);
			break;
		case TRACKER_PROTO_CMD_STORAGE_REPORT_TRUNK_FID:
			TRACKER_CHECK_LOGINED(pTask)
			result = tracker_deal_report_trunk_fid(pTask);
			break;
		case TRACKER_PROTO_CMD_STORAGE_FETCH_TRUNK_FID:
			TRACKER_CHECK_LOGINED(pTask)
			result = tracker_deal_get_trunk_fid(pTask);
			break;
		case TRACKER_PROTO_CMD_STORAGE_REPORT_TRUNK_FREE:
			TRACKER_CHECK_LOGINED(pTask)
			result = tracker_deal_report_trunk_free_space(pTask);
			break;
		case TRACKER_PROTO_CMD_TRACKER_JOIN_LEADER:
			result = tracker_deal_join_leader(pTask);
			break;
		case TRACKER_PROTO_CMD_TRACKER_PING_LEADER:
			result = tracker_deal_ping_leader(pTask);
			break;
		case TRACKER_PROTO_CMD_TRACKER_NOTIFY_NEXT_LEADER:
			result = tracker_deal_notify_next_leader(pTask);
			break;
		case TRACKER_PROTO_CMD_TRACKER_COMMIT_NEXT_LEADER:
			result = tracker_deal_commit_next_leader(pTask);
			break;
		case TRACKER_PROTO_CMD_TRACKER_NOTIFY_RESELECT_LEADER:
			result = tracker_deal_reselect_leader(pTask);
			break;
		default:
			logError("file: "__FILE__", line: %d, "  \
				"client ip: %s, unknown cmd: %d", \
				__LINE__, pTask->client_ip, \
				pHeader->cmd);
			pTask->send.ptr->length = sizeof(TrackerHeader);
			result = EINVAL;
			break;
	}

	pHeader = (TrackerHeader *)pTask->send.ptr->data;
	pHeader->status = result;
	pHeader->cmd = TRACKER_PROTO_CMD_RESP;
	long2buff(pTask->send.ptr->length - sizeof(TrackerHeader),
            pHeader->pkg_len);
	sf_send_add_event(pTask);

	return 0;
}
