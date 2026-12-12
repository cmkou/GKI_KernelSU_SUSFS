/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __WONDER_FALLBACK_H__
#define __WONDER_FALLBACK_H__

#include <linux/auxiliary_bus.h>

#define WONDER_FALLBACK_AUX_NAME "wondertap"
#define WONDER_FALLBACK_FULL_NAME "wonder.wondertap"

#ifdef CONFIG_ANDROID_WONDER_FALLBACK
int wonder_fallback_register(void);
void wonder_fallback_unregister(void);
bool wonder_is_fallback_auxdev(const struct auxiliary_device *adev);
#else
static inline int wonder_fallback_register(void)
{
	return 0;
}

static inline void wonder_fallback_unregister(void)
{
}

static inline bool wonder_is_fallback_auxdev(const struct auxiliary_device *adev)
{
	return false;
}
#endif

#endif /* __WONDER_FALLBACK_H__ */
