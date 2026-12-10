#include "stdafx.h"

#include <stdio.h>
#include <unistd.h>
#include <cellstatus.h>
#include <sys/prx.h>
#include <sys/ppu_thread.h>
#include <sys/timer.h>
#include <sys/time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <cell/cell_fs.h>

#include "miniz.h"
#include "allocator.h"
#include "vshtask.h"
#include "stdc.h"
#include "paf.h"
#include "vshmain.h"

SYS_MODULE_INFO(ps3load, 0, 1, 0);
SYS_MODULE_START(ps3load_entry);
SYS_MODULE_STOP(ps3load_stop);
SYS_MODULE_EXIT(ps3load_stop);

#define NONE		-1

//syscalls
#define SC_STOP_PRX_MODULE				482
#define SC_GET_PRX_MODULE_BY_ADDRESS	461
#define SC_RING_BUZZER					392
#define SC_PPU_THREAD_EXIT				41

//utils
#define BEEP1			{ system_call_3(SC_RING_BUZZER, 0x1004, 0x4, 0x6); }
#define MIN(a,b)		((a)<(b) ? (a) : (b))
#define IS_ON_XMB		(GetCooperationMode() == 0)

//thread
#define IDLE_POLL		(10*100)
#define STACK_SIZE		(32*1024)
#define EXIT_PRIO		0x000

//streaming
#define NET_CHUNK		(16 * 1024)
#define PATH_BUF_LEN	(CELL_FS_MAX_FS_PATH_LENGTH + 1)

//webman
#define WM_ADDR			0x7F000001	//127.0.0.1
#define WM_PORT			80
#define WM_TOUT_S		3			//send_wm_request timeout (seconds)
#define WM_TOUT_US		0			//send_wm_request timeout (microseconds)

//identity
#define PS3LOADTITLE    "PS3LoadPlugin "
#define	PS3LOADAUTHOR   "github:tbwcjw/ps3loadplugin"
#define PS3LOADVERSION	"V0.5"

//ps3load
#define PORT			4299
#define HAXX_MAGIC		0x48415858
#define ZIP_PATH		"/dev_hdd0/tmp/ps3load"
#define SELF_PATH		ZIP_PATH ".self"

#define ENDS_WITH(needle) (strlen(filename)>=strlen(needle) && !strcasecmp(filename + strlen(filename) - strlen(needle), needle))

sys_ppu_thread_t worker_thread_id = (uint64_t)NONE;
static int listen_socket = (int)NONE;
static volatile bool running = false;

// Large state lives in static storage, not on the 32 KB thread stack.
static uint8_t s_net_buf[NET_CHUNK];
static uint8_t s_dict[TINFL_LZ_DICT_SIZE];
static tinfl_decompressor s_inflator;


static inline void _sys_ppu_thread_exit(uint64_t val)
{
	system_call_1(SC_PPU_THREAD_EXIT, val);
}

static inline sys_prx_id_t prx_get_module_id_by_address(void *addr)
{
	system_call_1(SC_GET_PRX_MODULE_BY_ADDRESS, (uint64_t)(uint32_t)addr);
	return (sys_prx_id_t)p1;
}

static void sys_prx_stop_prx_module(sys_prx_id_t prx, uint64_t meminfo)
{
	system_call_3(SC_STOP_PRX_MODULE, prx, 0, meminfo);
}

static void wait_for_xmb(int timeout_s)
{
	uint8_t t = 0;
	while (running && (View_Find("explore_plugin") == 0))
	{
		if (++t > timeout_s)
		{
			break;
		}
		sys_timer_sleep(1);
	}
}

static void sclose(int *socket_e)
{
	if (!socket_e)
	{
		return;
	}

	if (*socket_e != -1)
	{
		int s = *socket_e;
		*socket_e = -1;

		shutdown(s, SHUT_RDWR);
		socketclose(s);
	}
}

static int connect_to_webman()
{
	struct sockaddr_in sin;
	int s;

	sin.sin_family = AF_INET;
	sin.sin_addr.s_addr = WM_ADDR;
	sin.sin_port = htons(WM_PORT);
	s = socket(AF_INET, SOCK_STREAM, 0);
	if (s < 0)
	{
		return -1;
	}

	if (connect(s, (struct sockaddr*)&sin, sizeof(sin)) < 0)
	{
		sclose(&s);
		return -1;
	}

	return s;
}

static int send_wm_request(const char *cmd)
{
	int wm_s = -1;
	wm_s = connect_to_webman();
	if (wm_s < 0)
	{
		return -1;
	}

	struct timeval tv;
	tv.tv_usec = WM_TOUT_US;
	tv.tv_sec = WM_TOUT_S;
	setsockopt(wm_s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	setsockopt(wm_s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

	if (wm_s >= 0)
	{
		char wm_cmd[1048];
		int cmd_len = snprintf(wm_cmd, sizeof(wm_cmd), "GET %s HTTP/1.0\r\n", cmd);

		if (cmd_len < 0 || cmd_len >= (int)sizeof(wm_cmd))
		{
			sclose(&wm_s);
			return -1;
		}

		send(wm_s, wm_cmd, cmd_len, 0);
		sclose(&wm_s);
		return 0;
	}
	return -1;
}

static int wait_for_webman(int timeout_s)
{
	int t = 0;

	while (running)
	{
		if (send_wm_request("/") >= 0)
		{
			return 0;
		}

		if (++t >= timeout_s)
		{
			break;
		}

		sys_timer_sleep(1);
	}

	return -1;
}

static void empty_directory(const char *path)
{
	int fd;
	CellFsDirent entry;
	uint64_t nread;

	if (cellFsOpendir(path, &fd) != CELL_FS_SUCCEEDED)
		return;

	while (1)
	{
		memset(&entry, 0, sizeof(entry));
		nread = 0;

		if (cellFsReaddir(fd, &entry, &nread) != CELL_FS_SUCCEEDED || nread == 0)
		{
			break;
		}

		if (!strcmp(entry.d_name, ".") || !strcmp(entry.d_name, ".."))
		{
			continue;
		}

		char newpath[0x440];

		int len = snprintf(newpath, sizeof(newpath), "%s/%s", path, entry.d_name);

		if (len < 0 || len >= (int)sizeof(newpath))
		{
			continue;
		}

		CellFsStat stat;

		if (cellFsStat(newpath, &stat) != CELL_FS_SUCCEEDED)
		{
			continue;
		}

		if ((stat.st_mode & CELL_FS_S_IFMT) == CELL_FS_S_IFDIR)
		{
			empty_directory(newpath);
			cellFsRmdir(newpath);
		}
		else
		{
			cellFsUnlink(newpath);
		}
	}

	cellFsClosedir(fd);
}

static int write_all(int fd, const uint8_t *p, size_t n)
{
	while (n > 0)
	{
		int w = write(fd, p, (int)n);
		if (w <= 0)
			return -1;
		p += w;
		n -= (size_t)w;
	}
	return 0;
}

static int receive_raw(int sock, uint32_t size, int fd)
{
	uint32_t pos = 0;

	while (pos < size)
	{
		uint32_t want = MIN(NET_CHUNK, size - pos);
		if (recv(sock, s_net_buf, want, MSG_WAITALL) != (int)want)
			return -1;
		if (write_all(fd, s_net_buf, want) < 0)
			return -1;
		pos += want;
	}
	return 0;
}

static int receive_inflate(int sock, uint32_t in_size, uint32_t out_size, int fd)
{
	uint32_t remaining = in_size;
	size_t in_avail = 0;
	size_t in_off = 0;
	size_t dict_ofs = 0;
	uint32_t total_out = 0;
	tinfl_status status = TINFL_STATUS_NEEDS_MORE_INPUT;

	tinfl_init(&s_inflator);

	for (;;)
	{
		// when the chunk is consumed and socket data remains
		if (in_off == in_avail && remaining > 0)
		{
			uint32_t want = MIN(NET_CHUNK, remaining);
			if (recv(sock, s_net_buf, want, MSG_WAITALL) != (int)want)
				return -1;

			remaining -= want;
			in_avail = want;
			in_off = 0;
		}

		size_t in_bytes = in_avail - in_off;
		size_t out_bytes = TINFL_LZ_DICT_SIZE - dict_ofs;
		uint32_t flags = TINFL_FLAG_PARSE_ZLIB_HEADER;
		if (remaining > 0 || in_off < in_avail)
			flags |= TINFL_FLAG_HAS_MORE_INPUT;

		status = tinfl_decompress(&s_inflator, s_net_buf + in_off, &in_bytes,
			s_dict, s_dict + dict_ofs, &out_bytes, flags);
		in_off += in_bytes;

		if (out_bytes)
		{
			if (write_all(fd, s_dict + dict_ofs, out_bytes) < 0)
				return -1;
			total_out += (uint32_t)out_bytes;
			dict_ofs = (dict_ofs + out_bytes) & (TINFL_LZ_DICT_SIZE - 1);
		}

		if (status == TINFL_STATUS_DONE)
			break;
		if (status < 0)                       // corrupt stream or adler mismatch
			return -1;
		if (status == TINFL_STATUS_NEEDS_MORE_INPUT && remaining == 0 && in_off == in_avail)
			return -1;                        // truncated stream
	}

	if (out_size && total_out != out_size)
		return -1;

	return 0;
}

static int receive_payload(int sock, uint32_t filesize, uint32_t uncompressed)
{
	int ret;
	int fd = open(SELF_PATH, CELL_FS_O_CREAT | CELL_FS_O_TRUNC | CELL_FS_O_WRONLY,
		S_IRWXU | S_IRWXG | S_IRWXO);
	if (fd < 0)
	{
		vshtask_notify("Failed to open");
		return -1;
	}

	ret = uncompressed ? receive_inflate(sock, filesize, uncompressed, fd) : receive_raw(sock, filesize, fd);
	close(fd);

	if (ret < 0)
		vshtask_notify("Receive or decompress failed");

	return ret;
}


static int payload_is_zip(void)
{
	uint8_t hdr[4] = { 0, 0, 0, 0 };
	int fd = open(SELF_PATH, CELL_FS_O_RDONLY, 0);
	int r;

	if (fd < 0)
		return 0;

	r = read(fd, hdr, sizeof(hdr));
	close(fd);

	//50 4B 03 04
	return r == (int)sizeof(hdr) && hdr[0] == 0x50 && hdr[1] == 0x4B && hdr[2] == 0x03 && hdr[3] == 0x04;
}

static size_t zip_read_cb(void *opaque, mz_uint64 file_ofs, void *buf, size_t n)
{
	int fd = *(int *)opaque;
	size_t done = 0;

	if (lseek(fd, (off_t)file_ofs, SEEK_SET) < 0)
		return 0;

	while (done < n)
	{
		int r = read(fd, (uint8_t *)buf + done, (int)(n - done));
		if (r <= 0)
			break;
		done += (size_t)r;
	}
	return done;
}

static size_t zip_write_cb(void *opaque, mz_uint64 file_ofs, const void *buf, size_t n)
{
	int fd = *(int *)opaque;
	(void)file_ofs;

	return write_all(fd, (const uint8_t *)buf, n) == 0 ? n : 0;
}

static void make_parent_dirs(const char *path)
{
	static char tmp[PATH_BUF_LEN];
	size_t base = strlen(ZIP_PATH);

	snprintf(tmp, sizeof(tmp), "%s", path);

	for (char *p = tmp + base + 1; *p; p++)
	{
		if (*p == '/')
		{
			*p = '\0';
			mkdir(tmp, 0777);
			*p = '/';
		}
	}
}


static int extract_zip(char *bootpath, size_t bootlen)
{
	static mz_zip_archive archive;
	static char path[PATH_BUF_LEN];
	static char filename[MZ_ZIP_MAX_ARCHIVE_FILENAME_SIZE];

	int zfd;
	int fd;
	int ok = 0;
	uint32_t i;
	uint32_t files;
	off_t size;

	zfd = open(SELF_PATH, CELL_FS_O_RDONLY, 0);
	if (zfd < 0)
	{
		vshtask_notify("Failed to reopen payload");
		return -1;
	}

	size = lseek(zfd, 0, SEEK_END);

	memset(&archive, 0, sizeof(archive));
	archive.m_pRead = zip_read_cb;
	archive.m_pIO_opaque = &zfd;

	if (size <= 0 || !mz_zip_reader_init(&archive, (mz_uint64)size, 0))
	{
		vshtask_notify("Failed to initalize zip reader");
		close(zfd);
		return -1;
	}

	files = mz_zip_reader_get_num_files(&archive);
	snprintf(bootpath, bootlen, "%s", files > 0 ? "" : SELF_PATH);

	for (i = 0; i < files; i++)
	{
		mz_zip_reader_get_filename(&archive, i, filename, sizeof(filename));

		size_t len = strlen(filename);

		int n = snprintf(path, sizeof(path), "%s%s%s",
			ZIP_PATH, filename[0] == '/' ? "" : "/", filename);
		if (n < 0 || n >= (int)sizeof(path))
			continue;

		make_parent_dirs(path);

		if (filename[len - 1] == '/')
			continue;                       // directory entry, parents already created

		if (ENDS_WITH("EBOOT.BIN") || ENDS_WITH(".self"))
			snprintf(bootpath, bootlen, "%s", path);

		fd = open(path, CELL_FS_O_CREAT | CELL_FS_O_TRUNC | CELL_FS_O_WRONLY,
			S_IRWXU | S_IRWXG | S_IRWXO);
		if (fd < 0)
		{
			vshtask_notify("Failed to create file from zip");
			ok = -1;
			break;
		}

		if (!mz_zip_reader_extract_to_callback(&archive, i, zip_write_cb, &fd, 0))
			vshtask_notify("Unable to extract file from zip");

		close(fd);
	}

	mz_zip_reader_end(&archive);
	close(zfd);
	return ok;
}

static void worker_thread(uint64_t arg)
{
	static char bootpath[PATH_BUF_LEN];
	static char cmd[1048];

	struct sockaddr_in server;
	int32_t ret;
	int32_t wbsock;
	uint32_t magic;
	uint32_t reserved;
	uint32_t filesize;
	uint32_t uncompressed;
	int f;

	bootpath[0] = '\0';

	wait_for_xmb(30);

	//check our connection to webman.
	if (wait_for_webman(10) < 0)
	{
		vshtask_notify("webMAN MOD not found, exiting.");
		running = false;
		goto done;
	}

	vshtask_notify(PS3LOADTITLE PS3LOADVERSION "\r\n" PS3LOADAUTHOR);

retry:
	sys_timer_usleep(IDLE_POLL);				//prevent busy wait
	if (!running)
	{
		goto done;
	}

	(void)arg;
	sclose(&listen_socket);

	mkdir(ZIP_PATH, 0777);
	empty_directory(ZIP_PATH);

	memset(&server, 0, sizeof(server));
	server.sin_family = AF_INET;
	server.sin_addr.s_addr = htonl(INADDR_ANY);
	server.sin_port = htons(PORT);

	listen_socket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (listen_socket < 0)
	{
		vshtask_notify("Listen socket failed to open");
		goto retry;
	}

	ret = bind(listen_socket, (struct sockaddr*)&server, sizeof(server));
	if (ret < 0)
	{
		vshtask_notify("Listen socket failed to bind");
		goto retry;
	}

	ret = listen(listen_socket, 10);
	if (ret < 0)
	{
		vshtask_notify("Listen socket failed to listen");
		goto retry;
	}

loop:
	while (running)
	{
		if (!running)
		{
			break;
		}

		sys_timer_usleep(IDLE_POLL);				//prevent busy wait

		f = accept(listen_socket, NULL, NULL);

		if (f < 0)
		{
			if (!running)
			{
				break;
			}
			vshtask_notify("Accept failed, recreating socket");
			sclose(&listen_socket);
			goto retry;
		}

		if (!running)
		{
			sclose(&f);
			break;
		}

		// header: magic, reserved, filesize, uncompressed
		magic = 0;
		ret = recv(f, &magic, sizeof(magic), MSG_WAITALL);
		if (ret != sizeof(magic))
		{
			vshtask_notify("No magic");
			sclose(&f);
			goto loop;
		}

		vshtask_notify("ps3load magic received!");

		if (magic != HAXX_MAGIC)
		{
			vshtask_notify("Invalid magic");
			sclose(&f);
			goto loop;
		}

		reserved = 0;
		ret = recv(f, &reserved, sizeof(reserved), MSG_WAITALL);
		if (ret != sizeof(reserved))
		{
			vshtask_notify("No reserved");
			sclose(&f);
			goto loop;
		}

		filesize = 0;
		ret = recv(f, &filesize, sizeof(filesize), MSG_WAITALL);
		if (ret != sizeof(filesize) || filesize == 0)
		{
			vshtask_notify("Invalid filesize");
			sclose(&f);
			goto loop;
		}

		uncompressed = 0;
		ret = recv(f, &uncompressed, sizeof(uncompressed), MSG_WAITALL);
		if (ret != sizeof(uncompressed))
		{
			vshtask_notify("No uncompressed");
			sclose(&f);
			goto loop;
		}

		vshtask_notify("Receiving data...");

		if (receive_payload(f, filesize, uncompressed) < 0)
		{
			sclose(&f);
			goto loop;
		}

		sclose(&f);

		if (payload_is_zip())
		{
			if (extract_zip(bootpath, sizeof(bootpath)) < 0)
			{
				goto loop;
			}
		}
		else
		{
			snprintf(bootpath, sizeof(bootpath), "%s", SELF_PATH);
		}

	mount:

		sys_timer_usleep(IDLE_POLL);

		if (!running)
		{
			goto done;
		}
		
		//exit to xmb
		if (!IS_ON_XMB)
		{
			wbsock = send_wm_request("/xmb.ps3$exit");
			if (wbsock < 0)
			{
				vshtask_notify("Waiting for process exit...");
			}
			wait_for_xmb(10);
		}

		//unmount
		wbsock = send_wm_request("/mount.ps3/unmount");
		if (wbsock < 0)
		{
			vshtask_notify("Failed to unmount emulated bdvd");
		}

		//reset app home
		wbsock = send_wm_request("/app_home.ps3");
		if (wbsock < 0)
		{
			vshtask_notify("Failed to reset app_home");
		}

		if (!strlen(bootpath))
		{
			continue;
		}


	launch:

		sys_timer_usleep(IDLE_POLL);

		if (!running)
		{
			goto done;
		}

		//launch 
		snprintf(cmd, sizeof(cmd), "/mount.ps3%s", bootpath);
		vshtask_notify(bootpath);
		wbsock = send_wm_request(cmd);
		if (wbsock < 0)
		{
			vshtask_notify("Failed to connect to webMAN");
			goto launch;
		}

		sys_timer_sleep(5);	 //don't remove this or him fukkin die
		if (IS_ON_XMB)
		{
			goto launch;
		}
	}

done:
	sclose(&listen_socket);
	sys_ppu_thread_exit(0);
}

static void finalize_module(void)
{
	uint64_t meminfo[5];

	sys_prx_id_t prx = prx_get_module_id_by_address((void*)finalize_module);

	meminfo[0] = 0x28;
	meminfo[1] = 2;
	meminfo[3] = 0;

	sys_prx_stop_prx_module(prx, (uint64_t)(uint32_t)meminfo);
}

extern "C" int ps3load_entry(void)
{
	if (running)
	{
		return SYS_PRX_RESIDENT;
	}

	running = true;
	sys_ppu_thread_create(&worker_thread_id, worker_thread, 0, 1000, STACK_SIZE, SYS_PPU_THREAD_CREATE_JOINABLE, "ps3load");

	_sys_ppu_thread_exit(0);
	return SYS_PRX_RESIDENT;
}

static void exit_thread(uint64_t arg)
{
	(void)arg;
	running = false;
	uint64_t ret = 0;

	if (listen_socket != (int)NONE)
	{
		sclose(&listen_socket);
	}

	if (worker_thread_id != (uint64_t)NONE)
	{
		sys_ppu_thread_join(worker_thread_id, &ret);
		worker_thread_id = (uint64_t)NONE;
	}
	sys_ppu_thread_exit(0);
}

extern "C" int ps3load_stop(void)
{
	uint64_t ret = 0;
	sys_ppu_thread_t exit_thread_id;

	sys_ppu_thread_create(&exit_thread_id, exit_thread, NULL, EXIT_PRIO, STACK_SIZE, SYS_PPU_THREAD_CREATE_JOINABLE, "ps3load_exit");
	sys_ppu_thread_join(exit_thread_id, &ret);

	finalize_module();

	_sys_ppu_thread_exit(0);
	return SYS_PRX_STOP_OK;
}