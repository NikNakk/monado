// Copyright 2026, Nick Kennedy
// SPDX-License-Identifier: BSL-1.0
#include "psvr2_eye_fit_client.h"

#ifdef PSVR2_EYE_FIT_IPC
#include "client/ipc_client_connection.h"
#include "ipc_client_generated.h"
#include "target_ipc_defaults.h"

#include <stdlib.h>
#include <sys/socket.h>
#include <sys/time.h>

struct eye_fit_client
{
	struct ipc_connection ipc;
};

struct eye_fit_client *
eye_fit_client_open(void)
{
	struct eye_fit_client *client = calloc(1, sizeof(*client));
	if (client == NULL) {
		return NULL;
	}
	const struct xrt_instance_info info = {.app_info.application_name = "PS VR2 lens fit"};
	const struct ipc_client_connection_info connection = {.socket_filename = XRT_IPC_MSG_SOCK_FILENAME};
	if (ipc_client_connection_init(&client->ipc, U_LOGGING_WARN, &connection, &info) != XRT_SUCCESS) {
		free(client);
		return NULL;
	}
	const struct timeval timeout = {.tv_sec = 1};
	const int fd = client->ipc.imc.ipc_handle;
	if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0 ||
	    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0 ||
	    ipc_call_system_devices_begin_feature(&client->ipc, XRT_DEVICE_FEATURE_EYE_TRACKING) != XRT_SUCCESS) {
		eye_fit_client_close(client);
		return NULL;
	}
	return client;
}

bool
eye_fit_client_read(struct eye_fit_client *client, struct eye_fit_reading *out)
{
	struct xrt_vec2 left = {0}, right = {0};
	*out = (struct eye_fit_reading){0};
	if (ipc_call_system_psvr2_eye_fit(&client->ipc, &out->valid_eyes, &out->lens_spacing_mm, &left, &right) !=
	    XRT_SUCCESS) {
		return false;
	}
	out->x_mm[0] = left.x;
	out->x_mm[1] = right.x;
	out->y_mm[0] = left.y;
	out->y_mm[1] = right.y;
	out->available = true;
	return true;
}

void
eye_fit_client_close(struct eye_fit_client *client)
{
	// Disconnect releases this client's feature reference on the service, even after a failed request.
	ipc_client_connection_fini(&client->ipc);
	free(client);
}

#else
#include <stddef.h>

struct eye_fit_client *
eye_fit_client_open(void)
{
	return NULL;
}

bool
eye_fit_client_read(struct eye_fit_client *client, struct eye_fit_reading *out)
{
	(void)client;
	(void)out;
	return false;
}

void
eye_fit_client_close(struct eye_fit_client *client)
{
	(void)client;
}
#endif
