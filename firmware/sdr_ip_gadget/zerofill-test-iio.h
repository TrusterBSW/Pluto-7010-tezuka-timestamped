/* iio.h factice pour zerofill-test.c (essai hors carte du mode zéro de sdr_ip_gadget) : déclarations seules */
#include <stddef.h>
#include <sys/types.h>
#include <stdbool.h>
struct iio_context; struct iio_device; struct iio_channel; struct iio_buffer;
struct iio_context *iio_create_local_context(void);
struct iio_device *iio_context_find_device(const struct iio_context *, const char *);
unsigned int iio_device_get_channels_count(const struct iio_device *);
struct iio_channel *iio_device_get_channel(const struct iio_device *, unsigned int);
void iio_channel_disable(struct iio_channel *); void iio_channel_enable(struct iio_channel *);
const char *iio_channel_get_id(const struct iio_channel *); bool iio_channel_is_scan_element(const struct iio_channel *);
struct iio_buffer *iio_device_create_buffer(const struct iio_device *, size_t, bool);
ssize_t iio_buffer_step(const struct iio_buffer *); void iio_buffer_destroy(struct iio_buffer *);
void iio_context_destroy(struct iio_context *);
void *iio_buffer_start(const struct iio_buffer *); ssize_t iio_buffer_push(struct iio_buffer *);
