/* SPDX-License-Identifier: GPL-2.0-only */
#undef TRACE_SYSTEM
#define TRACE_SYSTEM cpufreq_interactive

#if !defined(_TRACE_CPUFREQ_INTERACTIVE_H) || defined(TRACE_HEADER_MULTI_READ)
#define _TRACE_CPUFREQ_INTERACTIVE_H

#include <linux/tracepoint.h>

TRACE_EVENT(cpufreq_interactive_setspeed,
	TP_PROTO(u32 cpu_id, unsigned long targfreq, unsigned long actualfreq),
	TP_ARGS(cpu_id, targfreq, actualfreq),

	TP_STRUCT__entry(
		__field(u32, cpu_id)
		__field(unsigned long, targfreq)
		__field(unsigned long, actualfreq)
	),

	TP_fast_assign(
		__entry->cpu_id = cpu_id;
		__entry->targfreq = targfreq;
		__entry->actualfreq = actualfreq;
	),

	TP_printk("cpu=%u targ=%lu actual=%lu", __entry->cpu_id,
		  __entry->targfreq, __entry->actualfreq)
);

#endif

#include <trace/define_trace.h>
