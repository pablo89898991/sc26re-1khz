/* The output driver of the firmware, as it is, for haptic_test.py. */
#include "config.h"
#include "stub.h"
#include "../../../app/src/haptics_pwm_ibex.c"

void host_driver_reset(void)
{
	memset(haptics_channels, 0, sizeof(haptics_channels));
	atomic_set(&haptics_master_gain_db, 0);
	haptics_prng_state = 5323U;
}
/* what the hardware gets: PWM compare values (trackpads) or I2S samples (grips) of two channels */
void host_render(int grips, int n, int32_t *left, int32_t *right)
{
	for(int i = 0; i < n; i++)
	{
		float l = render_output_channel_sample(grips ? IBEX_HAPTICS_INDEX_LEFT_1 : IBEX_HAPTICS_INDEX_LEFT_0);
		float r = render_output_channel_sample(grips ? IBEX_HAPTICS_INDEX_RIGHT_1 : IBEX_HAPTICS_INDEX_RIGHT_0);

		left[i] = grips ? i2s_sample_from_float(l) : pwm_compare_from_sample(l);
		right[i] = grips ? i2s_sample_from_float(r) : pwm_compare_from_sample(r);
	}
}
