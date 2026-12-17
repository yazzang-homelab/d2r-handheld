// Small system services of the SDK: nn::oe (application environment), nn::time, nn::nifm, nn::socket and
// nn::ssl (the network, reported as not connected), nn::aoc (add-on content from --aoc .cnmt metadata), nn::util,
// nn::friends.
#define _GNU_SOURCE
#include "rt.h"
#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/random.h>
#include <unistd.h>
#include <time.h>

// --- nn::oe ---

// A random, local UUID for this save directory. Never use a host serial or a network identifier.
static uint8_t offline_uuid[16];
static pthread_once_t uuid_once = PTHREAD_ONCE_INIT;

static void load_offline_uuid(void) {
	if (!rt_config.save_dir) rt_die("GetPseudoDeviceId requires --save <directory>");
	int dir = open(rt_config.save_dir, O_DIRECTORY | O_CLOEXEC | O_RDONLY);
	if (dir < 0) rt_die("GetPseudoDeviceId: cannot open save directory");
	int fd = openat(dir, ".offline-uuid", O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
	close(dir);
	if (fd < 0 || flock(fd, LOCK_EX) != 0) rt_die("cannot open local UUID file");
	ssize_t n = read(fd, offline_uuid, sizeof offline_uuid);
	if (n == 0) {
		if (getrandom(offline_uuid, sizeof offline_uuid, 0) != sizeof offline_uuid) rt_die("cannot generate UUID");
		offline_uuid[6] = (offline_uuid[6] & 15) | 0x40;
		offline_uuid[8] = (offline_uuid[8] & 63) | 0x80;
		if (write(fd, offline_uuid, sizeof offline_uuid) != sizeof offline_uuid || fsync(fd) != 0)
			rt_die("cannot persist local UUID");
	} else if (n != sizeof offline_uuid) rt_die("cannot read local UUID");
	close(fd);
}

static uint32_t get_pseudo_device_id(void *out) {
	pthread_once(&uuid_once, load_offline_uuid);
	memcpy(out, offline_uuid, sizeof offline_uuid);
	return 0;
}

// nn::settings::LanguageCode: the language tag as up to seven characters, NUL-padded, returned in a register.
// Chosen from the host's LANG; the first matching prefix wins.
static uint64_t get_desired_language(void) {
	static const struct {
		const char *host, *code;
	} languages[] = {
		{"ja", "ja"},		{"en_GB", "en-GB"},	  {"en", "en-US"},		{"fr_CA", "fr-CA"}, {"fr", "fr"},
		{"de", "de"},		{"it", "it"},		  {"es_ES", "es"},		{"es", "es-419"},	{"ko", "ko"},
		{"zh_CN", "zh-Hans"}, {"zh_SG", "zh-Hans"}, {"zh", "zh-Hant"}, {"nl", "nl"},		{"pt_BR", "pt-BR"},
		{"pt", "pt"},		{"ru", "ru"},
	};
	const char *host = getenv("LANG"), *code = "en-US";
	for (size_t i = 0; host != NULL && i < sizeof languages / sizeof languages[0]; i++)
		if (strncmp(host, languages[i].host, strlen(languages[i].host)) == 0) {
			code = languages[i].code;
			break;
		}
	uint64_t packed = 0;
	memcpy(&packed, code, strlen(code));
	return packed;
}

// The device is a handheld that is never docked, and the game is always the application in focus, so none
// of the notifications the game enables (operation mode, performance mode, resume, focus) is ever queued.
enum { OPERATION_MODE_HANDHELD = 0, PERFORMANCE_MODE_NORMAL = 0, FOCUS_STATE_IN_FOCUS = 1 };

static void oe_ignore(void) {}

static int get_operation_mode(void) {
	return OPERATION_MODE_HANDHELD;
}

static int get_performance_mode(void) {
	return PERFORMANCE_MODE_NORMAL;
}

static int get_current_focus_state(void) {
	return FOCUS_STATE_IN_FOCUS;
}

static bool try_pop_notification_message(uint32_t *message) {
	(void)message;
	return false;
}

// --- nn::time ---

static _Atomic int time_initialized;

static uint32_t time_initialize(void) {
	time_initialized = 1;
	return 0;
}

static bool time_is_initialized(void) {
	return time_initialized;
}

// PosixTime, and the clock's time_point, are seconds since the Unix epoch.
static uint32_t get_current_time(int64_t *posix_time) {
	*posix_time = time(NULL);
	return 0;
}

static int64_t clock_now(void) {
	return time(NULL);
}

static int64_t clock_to_time_t(const int64_t *time_point) {
	return *time_point;
}

typedef struct {
	int16_t year;
	int8_t month, day, hour, minute, second;
} CalendarTime;
typedef struct {
	int32_t day_of_week, year_day;
	char standard_time_name[8];
	bool is_daylight_saving_time;
	int32_t utc_offset_seconds;
} CalendarAdditionalInfo;
_Static_assert(sizeof(CalendarTime) == 8 && sizeof(CalendarAdditionalInfo) == 24 &&
				   offsetof(CalendarAdditionalInfo, is_daylight_saving_time) == 16 &&
				   offsetof(CalendarAdditionalInfo, utc_offset_seconds) == 20,
			   "calendar layouts");

// Local time under the device's time zone rule, which here is the host's.
static uint32_t to_calendar_time(CalendarTime *calendar, CalendarAdditionalInfo *info, const int64_t *posix_time) {
	time_t t = *posix_time;
	struct tm tm;
	if (localtime_r(&t, &tm) == NULL) rt_die("nn::time::ToCalendarTime: time %lld is out of range", (long long)*posix_time);
	*calendar = (CalendarTime){(int16_t)(tm.tm_year + 1900), (int8_t)(tm.tm_mon + 1), (int8_t)tm.tm_mday,
							   (int8_t)tm.tm_hour, (int8_t)tm.tm_min, (int8_t)tm.tm_sec};
	if (info != NULL) {
		memset(info, 0, sizeof *info);
		info->day_of_week = tm.tm_wday;
		info->year_day = tm.tm_yday;
		strncpy(info->standard_time_name, tm.tm_zone, sizeof info->standard_time_name - 1);
		info->is_daylight_saving_time = tm.tm_isdst > 0;
		info->utc_offset_seconds = (int32_t)tm.tm_gmtoff;
	}
	return 0;
}

// --- nn::nifm, nn::socket ---
// The game's online side needs Nintendo's account and network services, which do not exist here. The network
// is reported as not connected, which is the state the game's offline play runs in.

// Callers only test for failure. The value the console's network service returns when nothing is connected
// is not in the game's modules; this is module 110 (nifm) with a description of our own.
#define RESULT_NETWORK_NOT_CONNECTED ((1u << 9) | 110u)

static uint32_t succeed(void) {
	return 0;
}

static void nifm_ignore(void) {}

static void submit_network_request(void) {
	static _Atomic unsigned calls;
	if (rt_config.trace && (!rt_config.offline_only || atomic_fetch_add(&calls, 1) < 4))
		rt_trace("nifm SubmitNetworkRequest");
}

static bool is_network_available(void) {
	static _Atomic unsigned calls;
	if (rt_config.trace && atomic_fetch_add(&calls, 1) < 8) rt_trace("nifm IsNetworkAvailable -> false");
	return false;
}

static bool is_network_request_on_hold(void) {
	static _Atomic unsigned calls;
	if (rt_config.trace && atomic_fetch_add(&calls, 1) < 8) rt_trace("nifm IsNetworkRequestOnHold -> false");
	return false;
}

// On the console this shows the system's error dialog for the failed request and returns its result.
static uint32_t handle_network_request_error_result(void) {
	static _Atomic unsigned calls;
	if (rt_config.trace && (!rt_config.offline_only || atomic_fetch_add(&calls, 1) < 4))
		rt_trace("nifm HandleNetworkRequestErrorResult");
	return RESULT_NETWORK_NOT_CONNECTED;
}

// Neither IP nor proxy configuration exists when the network is disconnected. The caller owns
// the output storage; leave it untouched on failure.
static uint32_t offline_configuration(void *out) {
	(void)out;
	return RESULT_NETWORK_NOT_CONNECTED;
}

// Name resolution without a network: the resolver's non-recoverable failure (EAI_FAIL in the SDK's
// BSD-derived numbering).
static int get_addr_info(const char *node, const char *service, const void *hints, void **result) {
	static _Atomic unsigned calls;
	(void)service, (void)hints, (void)result;
	if (rt_config.trace && (!rt_config.offline_only || atomic_fetch_add(&calls, 1) < 4))
		rt_trace("socket GetAddrInfo %s", node ? node : "(null)");
	return 4;
}

// NSD normally resolves console service names before socket address lookup. Offline there is no
// environment mapping. Neither variant should contact a host resolver or return a usable endpoint.
static uint32_t resolve_offline(char *out, const char *fqdn) {
	static _Atomic unsigned calls;
	(void)out;
	if (rt_config.trace && (!rt_config.offline_only || atomic_fetch_add(&calls, 1) < 4))
		rt_trace("nsd offline %.80s", fqdn ? fqdn : "(null)");
	return RESULT_NETWORK_NOT_CONNECTED;
}

// The module also queries the connection ID when cleaning up after a failed resolution. There is
// no connection to destroy. Do not interpret uninitialized connection storage as a host pointer.
static uint32_t connection_id(const void *connection, uint64_t *out) {
	if (!connection || !out) return 0xe27b; // SDK null argument
	*out = 0;
	return RESULT_NETWORK_NOT_CONNECTED;
}

// The TLS library starts and stops without a network; its connections are what would need one.
static void ssl_finalize(void) {}

// --- nn::util ---

// Exists so that a call to it keeps the symbol passed in from being discarded at link time.
static void refer_symbol(const void *symbol) {
	(void)symbol;
}

// --- nn::account ---
// One local user, already chosen when the game starts, with no network service account: the same position
// as a console user who never linked a Nintendo Account, which leaves the game's offline play.

typedef struct {
	uint64_t id[2]; // never all zero: that is the SDK's invalid Uid
} Uid;
typedef struct {
	Uid uid;
	uint64_t context;
} UserHandle;
_Static_assert(sizeof(UserHandle) == 24, "UserHandle layout");

// nn::account::ResultNetworkServiceAccountUnavailable: the account module (124), the first of the
// descriptions the game's own table of result names gives that name (200 to 269).
#define RESULT_NO_NETWORK_SERVICE_ACCOUNT ((200u << 9) | 124u)

static void account_initialize(void) {}

static bool try_open_preselected_user(UserHandle *handle) {
	*handle = (UserHandle){{{1, 0}}, 0};
	return true;
}

static uint32_t get_user_id(Uid *uid, const UserHandle *handle) {
	*uid = handle->uid;
	return 0;
}

static uint32_t ensure_network_service_account_available(const UserHandle *handle) {
	static _Atomic unsigned calls;
	(void)handle;
	if (rt_config.trace && (!rt_config.offline_only || atomic_fetch_add(&calls, 1) < 4))
		rt_trace("account EnsureNetworkServiceAccountAvailable -> none");
	return RESULT_NO_NETWORK_SERVICE_ACCOUNT;
}

// Nickname: UTF-8, NUL-terminated, 33 bytes of storage.
static uint32_t get_nickname(char *nickname, const Uid *uid) {
	(void)uid;
	memset(nickname, 0, 33);
	strcpy(nickname, "Player");
	return 0;
}

// --- nn::aoc ---
// Enumerate installed Add-On Content from unpacked Switch Content Meta (.cnmt) files in --aoc <dir>.
// Each valid AddOnContent .cnmt (ContentMetaType 0x82) stores its own Title ID at offset 0x00 and the
// parent Application Title ID at offset 0x20 (extended header); the Horizon OS AOC index is
// title_id - (app_title_id + 0x1000), e.g. 0x0100726014353001 - 0x0100726014353000 = 1.
enum { AOC_MAX = 64 };
static int32_t aoc_indices[AOC_MAX];
static int aoc_count;
static pthread_once_t aoc_once = PTHREAD_ONCE_INIT;

static uint64_t aoc_read_le64(const uint8_t *p) {
	uint64_t v = 0;
	for (int i = 0; i < 8; i++) v |= (uint64_t)p[i] << (8 * i);
	return v;
}

static uint16_t aoc_read_le16(const uint8_t *p) {
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static void aoc_add_index(int32_t index) {
	if (index <= 0 || index > 0xFFF || aoc_count >= AOC_MAX) return;
	for (int i = 0; i < aoc_count; i++) {
		if (aoc_indices[i] == index) return;
	}
	int pos = aoc_count++;
	while (pos > 0 && aoc_indices[pos - 1] > index) {
		aoc_indices[pos] = aoc_indices[pos - 1];
		pos--;
	}
	aoc_indices[pos] = index;
}

static void aoc_load_cnmt(const char *path) {
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return;
	uint8_t buf[64];
	ssize_t n = read(fd, buf, sizeof buf);
	close(fd);
	if (n < 0x2C) return;
	uint64_t title_id = aoc_read_le64(buf + 0x00);
	uint8_t meta_type = buf[0x0C];
	uint16_t ext_hdr_size = aoc_read_le16(buf + 0x0E);
	if (meta_type != 0x82 || ext_hdr_size < 12) return;
	uint64_t app_title_id = aoc_read_le64(buf + 0x20);
	uint64_t aoc_base = app_title_id + 0x1000ULL;
	if (title_id <= aoc_base || title_id - aoc_base > 0xFFFULL) return;
	aoc_add_index((int32_t)(title_id - aoc_base));
}

static void aoc_scan_dir(const char *dir_path, int depth) {
	DIR *d = opendir(dir_path);
	if (!d) return;
	struct dirent *ent;
	while ((ent = readdir(d)) != NULL) {
		if (ent->d_name[0] == '.') continue;
		char child[PATH_MAX];
		int len = snprintf(child, sizeof child, "%s/%s", dir_path, ent->d_name);
		if (len <= 0 || (size_t)len >= sizeof child) continue;
		size_t nlen = strlen(ent->d_name);
		if (nlen > 5 && strcmp(ent->d_name + nlen - 5, ".cnmt") == 0) {
			aoc_load_cnmt(child);
		} else if (depth < 2) {
			aoc_scan_dir(child, depth + 1);
		}
	}
	closedir(d);
}

static void load_aoc_list(void) {
	if (!rt_config.aoc_dir || !rt_config.aoc_dir[0]) return;
	aoc_scan_dir(rt_config.aoc_dir, 0);
	if (rt_config.trace) rt_trace("aoc dir=%s count=%d", rt_config.aoc_dir, aoc_count);
}

static int count_add_on_content(void) {
	pthread_once(&aoc_once, load_aoc_list);
	return aoc_count;
}

static int list_add_on_content(int32_t *indexes, int offset, int count) {
	pthread_once(&aoc_once, load_aoc_list);
	if (!indexes || offset < 0 || count <= 0 || offset >= aoc_count) return 0;
	int avail = aoc_count - offset;
	int n = count < avail ? count : avail;
	for (int i = 0; i < n; i++) indexes[i] = aoc_indices[offset + i];
	return n;
}

static void get_add_on_content_list_changed_event(void *system_event) {
	rt_initialize_system_event(system_event, true);
}

// --- nn::friends ---

// Callers only test for failure; the description is our own, in the friends module (121). There is no
// friends service to register play history with.
#define RESULT_NO_FRIENDS_SERVICE ((1u << 9) | 121u)

static uint32_t get_play_history_registration_key(void *key, const void *user, bool local) {
	(void)key, (void)user, (void)local;
	return RESULT_NO_FRIENDS_SERVICE;
}

// Presence publication requires an online account. Return failure from Initialize, before accepting
// a description. Notification polling, in contrast, is local and works with an empty queue.
static void presence_construct(void *presence) {
	memset(presence, 0, 224);
}

static uint32_t presence_initialize(void *presence, const Uid *uid) {
	(void)presence, (void)uid;
	return RESULT_NO_FRIENDS_SERVICE;
}

typedef struct {
	uint8_t mutex[32];
	Uid uid;
	_Atomic uint64_t initialized;
	_Alignas(8) uint8_t event[48];
} NotificationQueue;
_Static_assert(sizeof(NotificationQueue) == 104 && offsetof(NotificationQueue, event) == 56, "notification layout");

static atomic_bool friends_ready;

static uint32_t friends_initialize(void) {
	friends_ready = true;
	return 0;
}

static void friend_construct(void *entry) {
	memset(entry, 0, 512);
}

static uint32_t get_friend_list(int *count, void *entries, int offset, int capacity, const void *filter) {
	(void)entries, (void)filter;
	if (!friends_ready || !count || offset < 0 || capacity < 0) return RESULT_NO_FRIENDS_SERVICE;
	*count = 0; // No remote friends are present for the local account.
	return 0;
}

static void notification_queue_construct(NotificationQueue *queue) {
	memset(queue, 0, sizeof *queue);
	rt_initialize_mutex(queue->mutex, true);
}

static uint32_t notification_queue_initialize(NotificationQueue *queue, const Uid *uid) {
	if (!friends_ready || !uid || !(uid->id[0] | uid->id[1])) return RESULT_NO_FRIENDS_SERVICE;
	uint64_t expected = 0;
	if (!atomic_compare_exchange_strong(&queue->initialized, &expected, 1)) return RESULT_NO_FRIENDS_SERVICE;
	queue->uid = *uid;
	rt_initialize_system_event(queue->event, false);
	queue->initialized = 2;
	if (rt_config.trace) rt_trace("friends NotificationQueue initialized");
	return 0;
}

static void *notification_queue_event(NotificationQueue *queue) {
	return queue->initialized == 2 ? queue->event : NULL;
}

#define F(name, function) {name, (void *)(uintptr_t)(function)}
static const RtImport service_entries[] = {
	F("_ZN2nn2oe10InitializeEv", oe_ignore),
	F("_ZN2nn2oe17GetPseudoDeviceIdEPNS_4util4UuidE", get_pseudo_device_id),
	F("_ZN2nn2oe18GetDesiredLanguageEv", get_desired_language),
	F("_ZN2nn2oe16GetOperationModeEv", get_operation_mode),
	F("_ZN2nn2oe18GetPerformanceModeEv", get_performance_mode),
	F("_ZN2nn2oe20GetCurrentFocusStateEv", get_current_focus_state),
	F("_ZN2nn2oe25TryPopNotificationMessageEPj", try_pop_notification_message),
	F("_ZN2nn2oe27SetPerformanceConfigurationENS0_15PerformanceModeEi", oe_ignore),
	F("_ZN2nn2oe42SetOperationModeChangedNotificationEnabledEb", oe_ignore),
	F("_ZN2nn2oe44SetPerformanceModeChangedNotificationEnabledEb", oe_ignore),
	F("_ZN2nn2oe28SetResumeNotificationEnabledEb", oe_ignore),
	F("_ZN2nn2oe20SetFocusHandlingModeENS0_17FocusHandlingModeE", oe_ignore),
	F("_ZN2nn2oe15EnableRecordingEv", oe_ignore),
	F("_ZN2nn2oe16DisableRecordingEv", oe_ignore),
	F("_ZN2nn2oe16EnableScreenShotEv", oe_ignore),
	F("_ZN2nn2oe17DisableScreenShotEv", oe_ignore),
	F("_ZN2nn4time10InitializeEv", time_initialize),
	F("_ZN2nn4time13IsInitializedEv", time_is_initialized),
	F("_ZN2nn4time23StandardUserSystemClock14GetCurrentTimeEPNS0_9PosixTimeE", get_current_time),
	F("_ZN2nn4time23StandardUserSystemClock3nowEv", clock_now),
	F("_ZN2nn4time23StandardUserSystemClock9to_time_tERKNSt3__16chrono10time_pointINS0_17SystemClockTraitsENS3_"
	  "8durationIlNS2_5ratioILl1ELl1EEEEEEE",
	  clock_to_time_t),
	F("_ZN2nn4time14ToCalendarTimeEPNS0_12CalendarTimeEPNS0_22CalendarAdditionalInfoERKNS0_9PosixTimeE", to_calendar_time),
	F("_ZN2nn4nifm10InitializeEv", succeed),
	F("_ZN2nn4nifm20SubmitNetworkRequestEv", submit_network_request),
	F("_ZN2nn4nifm20CancelNetworkRequestEv", nifm_ignore),
	F("_ZN2nn4nifm22IsNetworkRequestOnHoldEv", is_network_request_on_hold),
	F("_ZN2nn4nifm18IsNetworkAvailableEv", is_network_available),
	F("_ZN2nn4nifm31HandleNetworkRequestErrorResultEv", handle_network_request_error_result),
	F("_ZN2nn4nifm26GetCurrentPrimaryIpAddressEPNS_6socket6InAddrE", offline_configuration),
	F("_ZN2nn4nifm22GetCurrentProxySettingEPNS0_12ProxySettingE", offline_configuration),
	F("_ZN2nn6socket10InitializeERKNS0_6ConfigE", succeed),
	F("_ZN2nn6socket8InetNtoaENS0_6InAddrE", inet_ntoa),
	F("_ZN2nn6socket11GetAddrInfoEPKcS2_PKNS0_8AddrInfoEPPS3_", get_addr_info),
	F("_ZN2nn3nsd7ResolveEPNS0_4FqdnERKS1_", resolve_offline),
	F("_ZN2nn3nsd9ResolveExEPNS0_4FqdnERKS1_", resolve_offline),
	F("nnsslConnectionGetConnectionId", connection_id),
	F("nnsslInitialize", succeed),
	F("nnsslFinalize", ssl_finalize),
	F("_ZN2nn4util11ReferSymbolEPKv", refer_symbol),
	F("_ZN2nn4util9TSNPrintfEPcmPKcz", snprintf),
	F("_ZN2nn4util8SNPrintfEPcmPKcz", snprintf),
	F("_ZN2nn7account10InitializeEv", account_initialize),
	F("_ZN2nn7account22TryOpenPreselectedUserEPNS0_10UserHandleE", try_open_preselected_user),
	F("_ZN2nn7account9GetUserIdEPNS0_3UidERKNS0_10UserHandleE", get_user_id),
	F("_ZN2nn7account36EnsureNetworkServiceAccountAvailableERKNS0_10UserHandleE", ensure_network_service_account_available),
	F("_ZN2nn7account11GetNicknameEPNS0_8NicknameERKNS0_3UidE", get_nickname),
	F("_ZN2nn3aoc17CountAddOnContentEv", count_add_on_content),
	F("_ZN2nn3aoc16ListAddOnContentEPiii", list_add_on_content),
	F("_ZN2nn3aoc31GetAddOnContentListChangedEventEPNS_2os11SystemEventE", get_add_on_content_list_changed_event),
	F("_ZN2nn7friends10InitializeEv", friends_initialize),
	F("_ZN2nn7friends6FriendC1Ev", friend_construct),
	F("_ZN2nn7friends13GetFriendListEPiPNS0_6FriendEiiRKNS0_12FriendFilterE", get_friend_list),
	F("_ZN2nn7friends12UserPresenceC1Ev", presence_construct),
	F("_ZN2nn7friends12UserPresence10InitializeERKNS_7account3UidE", presence_initialize),
	F("_ZN2nn7friends17NotificationQueueC1Ev", notification_queue_construct),
	F("_ZN2nn7friends17NotificationQueue10InitializeERKNS_7account3UidE", notification_queue_initialize),
	F("_ZN2nn7friends17NotificationQueue14GetSystemEventEv", notification_queue_event),
	F("_ZN2nn7friends29GetPlayHistoryRegistrationKeyEPNS0_26PlayHistoryRegistrationKeyERKNS_7account3UidEb",
	  get_play_history_registration_key),
};
const RtImportTable rt_service_imports = {service_entries, sizeof service_entries / sizeof service_entries[0]};
