#include "api/drop.h"
#include "api/init.h"
#include "api/seed.h"
#include "api/statistic.h"
#include "api/transmission.h"
#include "api/wipe.h"
#include "app/downlink.h"
#include "app/page.h"
#include "app/radio.h"
#include "app/schedule.h"
#include "app/uplink.h"
#include "lib/config.h"
#include "lib/error.h"
#include "lib/format.h"
#include "lib/logger.h"
#include "lib/octet.h"
#include "lib/thread.h"
#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

int server_sock;
struct sockaddr_in server_addr;

void stop(int sig) {
	signal(sig, SIG_DFL);
	trace("received signal %d\n", sig);

	atomic_store_explicit(&thread_pool.stopping, true, memory_order_release);

	if (close(server_sock) == -1) {
		error("failed to close socket because %s\n", errno_str());
	}
}

int main(int argc, char *argv[]) {
	srand((unsigned int)time(NULL));

	signal(SIGHUP, &stop);
	signal(SIGINT, &stop);
	signal(SIGTERM, &stop);

	logger_init();

	if (argc >= 2 && (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0)) {
		info("available command line flags\n");
		info("--name                -n   name of application              (%s)\n", name);
		info("--address             -a   ip address to bind               (%s)\n", address);
		info("--port                -p   port to listen on                (%hu)\n", port);
		info("--backlog             -b   backlog allowed on socket        (%hhu)\n", backlog);
		info("--queue-size          -qs  size of clients in queue         (%hhu)\n", queue_size);
		info("--least-workers       -lw  least amount of worker threads   (%hhu)\n", least_workers);
		info("--most-workers        -mw  most amount of worker threads    (%hhu)\n", most_workers);
		info("--bwt-key             -bk  random bytes for bwt signing     (%s)\n", bwt_key);
		info("--bwt-ttl             -bt  time to live for bwt expiry      (%u)\n", bwt_ttl);
		info("--database-directory  -dd  path to database directory       (%s)\n", database_directory);
		info("--database-buffer     -db  most bytes in database buffer    (%u)\n", database_buffer);
		info("--receive-timeout     -rt  seconds to wait for receiving    (%hhu)\n", receive_timeout);
		info("--send-timeout        -st  seconds to wait for sending      (%hhu)\n", send_timeout);
		info("--receive-packets     -rp  most packets allowed to receive  (%hhu)\n", receive_packets);
		info("--send-packets        -sp  most packets allowed to send     (%hhu)\n", send_packets);
		info("--receive-buffer      -rb  most bytes in receive buffer     (%u)\n", receive_buffer);
		info("--send-buffer         -sb  most bytes in send buffer        (%u)\n", send_buffer);
		info("--log-level           -ll  logging verbosity to print       (%s)\n", human_log_level(log_level));
		info("--log-receives        -lr  log incoming transmissions       (%s)\n", human_bool(log_receives));
		info("--log-transmits       -lt  log outgoing transmissions       (%s)\n", human_bool(log_transmits));
		info("--log-requests        -lq  log incoming requests            (%s)\n", human_bool(log_requests));
		info("--log-responses       -ls  log outgoing responses           (%s)\n", human_bool(log_responses));
		exit(0);
	}

	if (argc >= 2 && (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-v") == 0)) {
		info("nexus version %s %s\n", version, commit);
		info("written by simylein in c\n");
		exit(0);
	}

	uint8_t cmds = 0x00;
	int cf_errors = configure(argc, argv, &cmds);
	if (cf_errors != 0) {
		fatal("config contains %d errors\n", cf_errors);
		exit(1);
	}

	if (cmds != 0x00) {
		uint8_t row[512];
		uint8_t chunk[16384];
		uint8_t table[65536];
		octet_t db = {
				.directory = database_directory,
				.row = row,
				.row_len = sizeof(row),
				.chunk = chunk,
				.chunk_len = sizeof(chunk),
				.table = table,
				.table_len = sizeof(table),
		};

		if (cmds & 0x10 && init(&db) != 0) {
			fatal("failed to init database\n");
			exit(1);
		}

		if (cmds & 0x20 && seed(&db) != 0) {
			fatal("failed to seed database\n");
			exit(1);
		}

		if (cmds & 0x40 && wipe(&db) != 0) {
			fatal("failed to wipe database\n");
			exit(1);
		}

		if (cmds & 0x80 && drop(&db) != 0) {
			fatal("failed to drop database\n");
			exit(1);
		}

		exit(0);
	}

	page_init();

	info("starting nexus application\n");

	queue.tasks = malloc(queue_size * sizeof(*queue.tasks));
	if (queue.tasks == NULL) {
		fatal("failed to allocate %zu bytes for tasks because %s\n", queue_size * sizeof(*queue.tasks), errno_str());
		exit(1);
	}
	for (uint8_t index = 0; index < queue_size; index++) {
		atomic_init(&queue.tasks[index].sequence, index);
	}

	trace("spawning scaler thread\n");
	if ((errno = pthread_create(&thread_pool.scaler, NULL, &scaler, NULL)) != 0) {
		fatal("failed to spawn scaler thread because %s\n", errno_str());
		exit(1);
	}

	thread_pool.workers = malloc(most_workers * sizeof(*thread_pool.workers));
	if (thread_pool.workers == NULL) {
		fatal("failed to allocate %zu bytes for workers because %s\n", most_workers * sizeof(*thread_pool.workers), errno_str());
		exit(1);
	}

	for (uint8_t index = 0; index < least_workers; index++) {
		if (spawn(&thread_pool.workers[index], thread_pool.size, &thread, &fatal) == -1) {
			exit(1);
		}
		thread_pool.size++;
	}

	info("spawned %hhu worker threads\n", least_workers);

	if (transmission_init() == -1) {
		exit(1);
	}

	uint8_t row[255];
	uint8_t chunk[2048];
	uint8_t table[16384];
	octet_t db = {
			.directory = database_directory,
			.row = row,
			.row_len = sizeof(row),
			.chunk = chunk,
			.chunk_len = sizeof(chunk),
			.table = table,
			.table_len = sizeof(table),
	};

	if (statistic_init(&db) == -1) {
		warn("failed to init statistics\n");
	}

	if (uplink_init(&db) == -1) {
		exit(1);
	}

	if (downlink_init(&db) == -1) {
		exit(1);
	}

	info("spawned %hhu queue threads\n", 2);

	if (radio_init(&db) == -1) {
		exit(1);
	}

	if (schedule_init() == -1) {
		exit(1);
	}

	if ((server_sock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)) == -1) {
		fatal("failed to create socket because %s\n", errno_str());
		exit(1);
	}

	if (setsockopt(server_sock, SOL_SOCKET, SO_REUSEADDR, (int[]){1}, sizeof(int)) == -1) {
		fatal("failed to set socket reuse address because %s\n", errno_str());
		exit(1);
	}

	server_addr.sin_family = AF_INET;
	server_addr.sin_addr.s_addr = inet_addr(address);
	server_addr.sin_port = htons(port);

	if (bind(server_sock, (struct sockaddr *)&server_addr, sizeof(server_addr)) == -1) {
		fatal("failed to bind to socket because %s\n", errno_str());
		exit(1);
	}

	if (listen(server_sock, backlog) == -1) {
		fatal("failed to listen on socket because %s\n", errno_str());
		exit(1);
	}

	info("listening on %s:%d\n", inet_ntoa(server_addr.sin_addr), ntohs(server_addr.sin_port));

	time_t scaled = 0;
	while (true) {
		uint64_t tail = atomic_load_explicit(&queue.tail, memory_order_relaxed);
		task_t *slot = &queue.tasks[tail % queue_size];

		if (atomic_load_explicit(&slot->sequence, memory_order_acquire) != tail) {
			pthread_mutex_lock(&queue.lock);
			atomic_exchange_explicit(&queue.producer_wait, 1, memory_order_acq_rel);

			while (atomic_load_explicit(&slot->sequence, memory_order_acquire) != tail) {
				warn("waiting for queue slot to become available\n");
				pthread_cond_wait(&queue.available, &queue.lock);
			}

			atomic_exchange_explicit(&queue.producer_wait, 0, memory_order_acq_rel);
			pthread_mutex_unlock(&queue.lock);
		}

		time_t now = time(NULL);

		uint8_t pool_load = atomic_load_explicit(&thread_pool.load, memory_order_relaxed);
		uint8_t pool_size = atomic_load_explicit(&thread_pool.size, memory_order_relaxed);

		if (pool_load >= pool_size && pool_size < most_workers) {
			pthread_mutex_lock(&thread_pool.lock);
			pthread_cond_signal(&thread_pool.scale);
			pthread_mutex_unlock(&thread_pool.lock);
			scaled = now;
		}

		if (pool_load <= pool_size / 2 && pool_size > least_workers && now - scaled >= 2) {
			pthread_mutex_lock(&thread_pool.lock);
			pthread_cond_signal(&thread_pool.scale);
			pthread_mutex_unlock(&thread_pool.lock);
			scaled = now;
		}

		struct sockaddr_in client_addr;
		int client_sock = accept(server_sock, (struct sockaddr *)&client_addr, &(socklen_t){sizeof(client_addr)});

		if (atomic_load_explicit(&thread_pool.stopping, memory_order_acquire) == true) {
			pthread_mutex_lock(&queue.lock);
			pthread_cond_broadcast(&queue.filled);
			pthread_mutex_unlock(&queue.lock);
			break;
		}

		if (client_sock == -1) {
			error("failed to accept client because %s\n", errno_str());
			continue;
		}

		slot->client_sock = client_sock;
		memcpy(&slot->client_addr, &client_addr, sizeof(client_addr));
		uint8_t size = atomic_fetch_add_explicit(&queue.size, 1, memory_order_relaxed);

		atomic_store_explicit(&slot->sequence, tail + 1, memory_order_release);
		atomic_store_explicit(&queue.tail, tail + 1, memory_order_relaxed);

		if (atomic_fetch_add_explicit(&queue.consumer_wait, 0, memory_order_acq_rel) != 0) {
			pthread_mutex_lock(&queue.lock);
			pthread_cond_signal(&queue.filled);
			pthread_mutex_unlock(&queue.lock);
		}
		trace("main thread increased queue size to %hhu\n", size + 1);
	}

	pthread_mutex_lock(&thread_pool.lock);

	if (atomic_load_explicit(&thread_pool.load, memory_order_acquire) > 0) {
		info("waiting for %hhu threads...\n", thread_pool.load);
	}
	while (atomic_load_explicit(&thread_pool.load, memory_order_acquire) > 0) {
		trace("waiting for %hhu connections to close\n", thread_pool.load);
		pthread_cond_wait(&thread_pool.available, &thread_pool.lock);
	}

	pthread_mutex_unlock(&thread_pool.lock);

	pthread_cancel(thread_pool.scaler);
	pthread_join(thread_pool.scaler, NULL);
	for (uint8_t index = 0; index < thread_pool.size; index++) {
		join(&thread_pool.workers[index], index);
	}

	free(queue.tasks);
	free(thread_pool.workers);

	page_close();
	page_free();

	for (uint8_t index = 0; index < comms.radios_len; index++) {
		if (pthread_cancel(comms.workers[index].thread) == -1) {
			error("failed to cancel radio thread %02x%02x\n", (*comms.radios[index].id)[0], (*comms.radios[index].id)[1]);
		};
		trace("waiting for radio %02x%02x to finish\n", (*comms.radios[index].id)[0], (*comms.radios[index].id)[1]);
		if (pthread_join(comms.workers[index].thread, NULL) == -1) {
			error("failed to join radio thread %02x%02x\n", (*comms.radios[index].id)[0], (*comms.radios[index].id)[1]);
		}
		if (close(comms.workers[index].arg.spi_fd) == -1) {
			error("failed to close ioctl because %s\n", errno_str());
		}
		if (close(comms.workers[index].arg.gpio_int_fd) == -1) {
			error("failed to close ioctl because %s\n", errno_str());
		}
		if (close(comms.workers[index].arg.gpio_reset_fd) == -1) {
			error("failed to close ioctl because %s\n", errno_str());
		}
		free(comms.radios[index].id);
		free(comms.radios[index].spi_device);
		free(comms.radios[index].gpio_device);
		free(comms.workers[index].arg.db.row);
	}

	for (uint8_t index = 0; index < comms.devices_len; index++) {
		free(comms.devices[index].id);
		free(comms.devices[index].tag);
		free(comms.devices[index].key);
	}

	free(comms.workers);
	free(comms.radios);
	free(comms.devices);

	if (statistic_save(&db) == -1) {
		warn("failed to save statistics\n");
	}

	if (pthread_cancel(transmissions.worker.thread) == -1) {
		error("failed to cancel transmission thread\n");
	};
	if (pthread_join(transmissions.worker.thread, NULL) == -1) {
		error("failed to join transmission thread\n");
	}

	free(streams.ptr);
	free(transmissions.ptr);

	pthread_mutex_lock(&uplinks.lock);

	if (uplinks.size > 0) {
		info("waiting for %hu uplinks...\n", uplinks.size);
	}
	while (uplinks.size > 0) {
		trace("waiting for %hu uplinks in queue\n", uplinks.size);
		pthread_cond_wait(&uplinks.available, &uplinks.lock);
	}

	pthread_mutex_unlock(&uplinks.lock);

	if (pthread_cancel(uplinks.worker.thread) == -1) {
		error("failed to cancel uplink thread\n");
	};
	if (pthread_join(uplinks.worker.thread, NULL) == -1) {
		error("failed to join uplink thread\n");
	}

	free(uplinks.worker.arg.db.row);
	for (uint8_t index = 0; index < uplinks.worker.arg.hosts_len; index++) {
		free(uplinks.worker.arg.hosts[index].id);
		free(uplinks.worker.arg.hosts[index].address);
		free(uplinks.worker.arg.hosts[index].username);
		free(uplinks.worker.arg.hosts[index].password);
	}
	free(uplinks.worker.arg.hosts);

	pthread_mutex_lock(&downlinks.lock);

	if (downlinks.size > 0) {
		info("waiting for %hu downlinks...\n", downlinks.size);
	}
	while (downlinks.size > 0) {
		trace("waiting for %hu downlinks in queue\n", downlinks.size);
		pthread_cond_wait(&downlinks.available, &downlinks.lock);
	}

	pthread_mutex_unlock(&downlinks.lock);

	if (pthread_cancel(downlinks.worker.thread) == -1) {
		error("failed to cancel downlink thread\n");
	};
	if (pthread_join(downlinks.worker.thread, NULL) == -1) {
		error("failed to join downlink thread\n");
	}

	free(downlinks.worker.arg.db.row);
	for (uint8_t index = 0; index < downlinks.worker.arg.hosts_len; index++) {
		free(downlinks.worker.arg.hosts[index].id);
		free(downlinks.worker.arg.hosts[index].address);
		free(downlinks.worker.arg.hosts[index].username);
		free(downlinks.worker.arg.hosts[index].password);
	}
	free(downlinks.worker.arg.hosts);

	free(schedules.ptr);

	info("graceful shutdown complete\n");
	exit(0);
}
