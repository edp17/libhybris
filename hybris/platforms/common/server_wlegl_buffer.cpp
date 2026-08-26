/*
 * Copyright © 2012 Collabora, Ltd.
 *
 * Permission to use, copy, modify, distribute, and sell this software and
 * its documentation for any purpose is hereby granted without fee, provided
 * that the above copyright notice appear in all copies and that both that
 * copyright notice and this permission notice appear in supporting
 * documentation, and that the name of the copyright holders not be used in
 * advertising or publicity pertaining to distribution of the software
 * without specific, written prior permission.  The copyright holders make
 * no representations about the suitability of this software for any
 * purpose.  It is provided "as is" without express or implied warranty.
 *
 * THE COPYRIGHT HOLDERS DISCLAIM ALL WARRANTIES WITH REGARD TO THIS
 * SOFTWARE, INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND
 * FITNESS, IN NO EVENT SHALL THE COPYRIGHT HOLDERS BE LIABLE FOR ANY
 * SPECIAL, INDIRECT OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER
 * RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION OF
 * CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN
 * CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include <android-config.h>
#include <cstring>
#include <cassert>
#include <cstdio>
#include <unistd.h>

#include "server_wlegl_buffer.h"
#include "server_wlegl_private.h"

#include <hybris/gralloc/gralloc.h>

/*
 * Samsung Exynos5433 native-handle compatibility.
 *
 * Android 11 / universal5433 gralloc transports 39 data words while
 * the CM14.1 Exynos5433 gralloc used by the Sailfish host accepts 37.
 *
 * This is not a truncation.  The two private_handle_t layouts differ
 * internally, so translate the semantic fields understood by CM14.1
 * and let host gralloc recreate process-local ION handles and bases.
 */
enum {
    EXYNOS5433_ANDROID11_TOTAL_WORDS = 39,
    EXYNOS5433_CM14_TOTAL_WORDS = 37,
    EXYNOS5433_PRIVATE_HANDLE_MAGIC = 0x03141592
};

enum {
    A11_MAGIC = 3,
    A11_FLAGS = 4,
    A11_SIZE = 5,
    A11_SIZE1 = 6,
    A11_SIZE2 = 7,
    A11_OFFSET = 8,
    A11_FORMAT = 9,
    A11_WIDTH = 14,
    A11_HEIGHT = 15,
    A11_STRIDE = 16,
    A11_VSTRIDE = 17
};

enum {
    CM14_MAGIC = 3,
    CM14_FLAGS = 4,
    CM14_SIZE = 5,
    CM14_OFFSET = 6,
    CM14_FORMAT = 7,
    CM14_WIDTH = 8,
    CM14_HEIGHT = 9,
    CM14_STRIDE = 10,
    CM14_VSTRIDE = 11,
    CM14_MALI_INTERNAL_FORMAT_LO = 33,
    CM14_MALI_INTERNAL_FORMAT_HI = 34
};

static bool
is_exynos5433_android11_handle(const native_handle_t *handle)
{
    if (!handle)
        return false;

    /*
     * These offsets describe the 32-bit Exynos5433 private_handle_t ABI.
     */
    if (sizeof(void *) != 4)
        return false;

    if (handle->version != sizeof(native_handle_t))
        return false;

    if (handle->numFds < 1 || handle->numFds > 3)
        return false;

    if (handle->numFds + handle->numInts !=
            EXYNOS5433_ANDROID11_TOTAL_WORDS)
        return false;

    return handle->data[A11_MAGIC] ==
            EXYNOS5433_PRIVATE_HANDLE_MAGIC;
}

static native_handle_t *
translate_exynos5433_android11_handle(const native_handle_t *source)
{
    const int num_fds = source->numFds;
    const int num_ints =
        EXYNOS5433_CM14_TOTAL_WORDS - num_fds;

    native_handle_t *target =
        native_handle_create(num_fds, num_ints);

    if (!target)
        return NULL;

    /*
     * Initialise the full CM14 transport payload.  CM14 advertises
     * 37 total data words although only a prefix has named fields.
     */
    std::memset(
        target->data,
        0,
        EXYNOS5433_CM14_TOTAL_WORDS *
            sizeof(target->data[0]));

    /*
     * Give the temporary translated handle its own FDs.
     *
     * hybris_gralloc_import_buffer() will subsequently clone these
     * again for the persistent RemoteWindowBuffer handle.
     */
    for (int i = 0; i < num_fds; ++i)
        target->data[i] = -1;

    for (int i = 0; i < num_fds; ++i) {
        target->data[i] = dup(source->data[i]);

        if (target->data[i] < 0) {
            std::fprintf(
                stderr,
                "libhybris-wlegl: Exynos5433 translation: "
                "dup failed for fd slot %d\n",
                i);

            native_handle_close(target);
            native_handle_delete(target);
            return NULL;
        }
    }

    /*
     * Samsung keeps fd/fd1/fd2 at fixed physical data[] positions.
     * When fewer than three are real descriptors, the remaining
     * positions are ordinary integer slots and should contain -1.
     */
    for (int i = num_fds; i < 3; ++i)
        target->data[i] = -1;

    target->data[CM14_MAGIC] =
        source->data[A11_MAGIC];

    target->data[CM14_FLAGS] =
        source->data[A11_FLAGS];

    target->data[CM14_SIZE] =
        source->data[A11_SIZE];

    target->data[CM14_OFFSET] =
        source->data[A11_OFFSET];

    target->data[CM14_FORMAT] =
        source->data[A11_FORMAT];

    target->data[CM14_WIDTH] =
        source->data[A11_WIDTH];

    target->data[CM14_HEIGHT] =
        source->data[A11_HEIGHT];

    target->data[CM14_STRIDE] =
        source->data[A11_STRIDE];

    target->data[CM14_VSTRIDE] =
        source->data[A11_VSTRIDE];

    /*
     * Host Mali r15p0 consumes a 64-bit internal/allocation format
     * from CM14 data[33]/data[34] (physical handle +0x90/+0x94).
     *
     * Android 11 uses the corresponding physical area for
     * process-local base-address state, so those Android words must
     * not be copied.  For this linear RGB compatibility path,
     * synthesize the Mali internal format from the public HAL format
     * with no upper-word format modifiers.
     */
    target->data[CM14_MALI_INTERNAL_FORMAT_LO] =
        target->data[CM14_FORMAT];
    target->data[CM14_MALI_INTERNAL_FORMAT_HI] = 0;

    /*
     * CM14 data[12..17] intentionally remain zero:
     *
     *   base/base1/base2
     *   handle/handle1/handle2
     *
     * These are host-process state.  CM14 gralloc recreates them.
     *
     * CM14 data[33]/data[34] contain the 64-bit Mali internal format
     * required by the host r15p0 EGL implementation.  The remaining
     * unnamed CM14 transport-tail words stay zero rather than
     * receiving Android-11-only metadata.
     */

    static bool reported_translation = false;

    if (!reported_translation) {
        std::fprintf(
            stderr,
            "libhybris-wlegl: translating Exynos5433 Android11 "
            "native handle %d+%d -> %d+%d; "
            "size=%d/%d/%d format=0x%x "
            "%dx%d stride=%d vstride=%d\n",
            source->numFds,
            source->numInts,
            target->numFds,
            target->numInts,
            source->data[A11_SIZE],
            source->data[A11_SIZE1],
            source->data[A11_SIZE2],
            source->data[A11_FORMAT],
            source->data[A11_WIDTH],
            source->data[A11_HEIGHT],
            source->data[A11_STRIDE],
            source->data[A11_VSTRIDE]);

        reported_translation = true;
    }

    return target;
}

static void
destroy(struct wl_client *client, struct wl_resource *resource)
{
	wl_resource_destroy(resource);
}

static const struct wl_buffer_interface server_wlegl_buffer_impl = {
	destroy
};

server_wlegl_buffer *
server_wlegl_buffer_from(struct wl_resource *buffer)
{
	if (!buffer)
		return NULL;
	return static_cast<server_wlegl_buffer *>(wl_resource_get_user_data(buffer));
}

static void
server_wlegl_buffer_dtor(struct wl_resource *resource)
{
	server_wlegl_buffer *buffer = server_wlegl_buffer_from(resource);
	buffer->buf->common.decRef(&buffer->buf->common);
	delete buffer;
}

server_wlegl_buffer *
server_wlegl_buffer_create(wl_client *client,
			   uint32_t id,
			   int32_t width,
			   int32_t height,
			   int32_t stride,
			   int32_t format,
			   int64_t usage,
			   buffer_handle_t handle,
			   server_wlegl *wlegl)
{
	server_wlegl_buffer *buffer = new server_wlegl_buffer;
	int ret;

	buffer->wlegl = wlegl;
	buffer->resource = wl_resource_create(client, &wl_buffer_interface, 1, id);
	wl_resource_set_implementation(buffer->resource, &server_wlegl_buffer_impl, buffer, server_wlegl_buffer_dtor);

	buffer_handle_t import_handle = handle;
	native_handle_t *translated_handle = NULL;

	if (is_exynos5433_android11_handle(handle)) {
		translated_handle =
			translate_exynos5433_android11_handle(handle);

		if (!translated_handle) {
			delete buffer;
			return NULL;
		}

		import_handle = translated_handle;
	}

	const native_handle_t* out_handle = NULL;
	ret = hybris_gralloc_import_buffer(import_handle, &out_handle);

	if (translated_handle) {
		native_handle_close(translated_handle);
		native_handle_delete(translated_handle);
	}

	if (ret) {
		delete buffer;
		return NULL;
	}

	buffer->buf = new RemoteWindowBuffer(
	        width, height, stride, format, usage, out_handle);
	buffer->buf->common.incRef(&buffer->buf->common);
	return buffer;
}

server_wlegl_buffer *
server_wlegl_buffer_create_server(wl_client *client,
			   int32_t width,
			   int32_t height,
			   int32_t stride,
			   int32_t format,
			   int64_t usage,
			   buffer_handle_t handle,
			   server_wlegl *wlegl)
{
	server_wlegl_buffer *buffer = new server_wlegl_buffer;

	buffer->wlegl = wlegl;
	buffer->resource = wl_resource_create(client, &wl_buffer_interface, 1, 0);
	wl_resource_set_implementation(buffer->resource, &server_wlegl_buffer_impl, buffer, server_wlegl_buffer_dtor);

	buffer->buf = new RemoteWindowBuffer(
	        width, height, stride, format, usage, handle);
	buffer->buf->setAllocated(true);
	buffer->buf->common.incRef(&buffer->buf->common);
	return buffer;
}

