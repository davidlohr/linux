.. SPDX-License-Identifier: GPL-2.0

==================================
CXL Hotness Monitoring Unit Driver
==================================

CXL r3.2 introduced the CXL Hotness Monitoring Unit (CHMU). A CHMU allows
software running on a CXL Host to identify hot memory ranges, that is those with
higher access frequency relative to other memory ranges.

A given Logical Device (presentation of a CXL memory device seen by a particular
host) can provide 1 or more CHMU each of which supports 1 or more separately
programmable CHMU Instances (CHMUI). These CHMUI are mostly independent with
the exception that there can be restrictions on them tracking the same memory
regions. The CHMUs are always completely independent.
The naming of the units is cxl_hmu_memX.Y.Z where memX matches the naming
of the memory device in /sys/bus/cxl/devices/, Y is the CHMU index and
Z is the CHMUI index with the CHMU.

Each CHMUI provides a ring buffer structure known as the Hot List from which the
host can read back entries that describe the hotness of a particular region of
memory (Hot List Units). The Hot List Unit combines a Unit Address and an access
count for the particular address. Unit address to DPA requires multiplication
by the unit size. Thus, for large unit sizes the device may support higher
counts. It is these Hot List Units that the driver provides via a perf AUX
buffer by copying them from PCI BAR space.

The unit size at which hotness is measured is configurable for each CHMUI and
all measurement is done in Device Physical Address space. To relate this to
Host Physical Address space the HDM (Host-Managed Device Memory) decoder
configuration must be taken into account to reflect the placement in a
CXL Fixed Memory Window and any interleaving.

The CHMUI can support interrupts on fills above a watermark, or on overflow
of the hotlist.

A CHMUI can support two different basic modes of operation. Epoch and
Always On. These affect what is placed on the hotlist. Note that the actual
implementation of tracking is implementation defined and likely to be
inherently imprecise in that the hottest pages may not be discovered due to
resource exhaustion and the hotness counts may not represent accurately how
hot they are. The specification allows for a very high degree of flexibility
in implementation, important as it is likely that a number of different
hardware implementations will be chosen to suit particular silicon and accuracy
budgets.

Operation and configuration
===========================

Each CHMUI is a device under /sys/bus/cxl/devices/hmu_memX.Y/hmu_memX.Y.Z.
The PMU exists for every instance with the fill-threshold interrupt and a
vector to deliver it. An instance whose Interrupt Message Number has no
vector is still registered, with the warning "no vector for interrupt
message number N (-errno): no interrupt, no PMU", and so is one whose vector
the driver could not request ("interrupt N not available (-errno): no PMU").

An instance has one user at a time, shown by its "owner" attribute. An open
perf event holds the instance from perf_event_open() until the event is
closed, whether or not it is enabled, so a second event on the same PMU, or
an event on an instance that another user holds, fails to open with -EBUSY.
So does an event whose range overlaps that of a held sibling instance when
the instances do not support Address Overlap. Opening an event needs
CAP_PERFMON, since the hotlist carries raw device physical addresses. See
Documentation/ABI/testing/sysfs-bus-cxl-hmu for the per-instance
attributes; the configuration files there are for in-kernel users and have
no effect on an event, which is configured by the parameters below alone.

The device reports the width of its counter only once the unit size is
programmed, so opening an event programs the event's unit size into the
instance, which it holds by then and which is not enabled. A
hotness_threshold that does not fit the counter fails the open with -EINVAL,
and a device that reports no usable width fails it with -EIO.

An event that is open can still fail to start, when the device does not
follow: it does not come out of a counter reset or an enable in time, or
shows no counter width. The kernel logs "start failed (-errno)" once, and
the event then stays open and records nothing until it is closed. The
device is not tried again for it; open a new event.

An example command line is below. The event counts for the whole device,
not for a task or a cgroup: it is opened system-wide, as with -a. A
per-task event (a command without -a) fails with -EOPNOTSUPP and a cgroup's
event (-G) with -EINVAL. The PMU is served by one CPU, the one in its
"cpumask" attribute, which is what perf opens the event on; the kernel puts
the event there whatever CPU it was asked for::

  $perf record -a  -e cxl_hmu_mem0.0.0/epoch_type=0,access_type=6,\
  hotness_threshold=1024,epoch_multiplier=4,epoch_scale=4,range_base=0,\
  range_size=4,randomized_downsampling=0,hotness_granual=12/ -- sleep 10

  $perf report --dump-raw-trace

which will produce a list of hotlist entries, one per line with a short header
to provide sufficient information to interpret the entries::

  . ... CXL_HMU data: size 33512 bytes
  Header 0: units: 29c counter_width 10
  Header 1 : deadbeef
  0000000000000283
  0000000000010364
  0000000000020366
  000000000003033c
  0000000000040343
  00000000000502ff
  000000000006030d
  000000000007031a
  ...

The least significant counter_width bits (here 16, hex 10) are the counter
value, all higher bits are the unit index.  Multiply by the unit size
to get a Device Physical Address.

The AUX data is a sequence of records, each a 16 byte header followed by
8 byte entries: bits 15:0 of the first header word are the number of
entries in the record, bits 23:16 the counter width, and the second word is
the magic 0xdeadbeef. Each hotlist the driver drains, on an interrupt or
when the event stops, is written as one record in its own AUX output. A
decoder reads record by record, as perf report does above, rather than
assuming one header per AUX output.

The two ways of losing data have a flag each. A hotlist overflow reported
by a device that loses hot units for it marks the AUX record as partial
(PERF_AUX_FLAG_PARTIAL): what was read is sound, but units that became hot
while the list was full are missing. A device whose postponed_overflow
attribute is 1 inserts those units later, loses none, and its records are
not marked. The instance's "overflows" attribute counts either kind.

The free space of the AUX buffer is looked up at every delivery, and only
what fits is taken from the device. If entries are left behind for want of
room the record is marked truncated (PERF_AUX_FLAG_TRUNCATED) and perf
disables the event, as for any AUX PMU whose reader fell behind. Stopping
the event writes what the reader has made room for by then; the rest is
discarded and counted in the instance's "dropped" attribute, so a loss in
the kernel can be told from one in the device. A larger -m,,N buffer or a
longer epoch keeps up.

A parameter left at 0 takes a default: the smallest unit size and down
sampling factor the device supports, its shortest epoch when epoch_scale
and epoch_multiplier are both 0 (one of them alone at 0 is -EINVAL), and
the whole device as the range. access_type has no default and must be one
the device supports. The bits of config that none of the parameters covers
must be 0, else the event fails to open with -EINVAL.

The parameters are as follows:

epoch_type
----------

Two values may be supported::

  0 - Epoch based operation
  1 - Always on operation


0. Epoch Based Operation
~~~~~~~~~~~~~~~~~~~~~~~~

An Epoch is a period of time after which a counter is assessed for hotness.

The device may have a global sense of an Epoch but it may also operate them on
a per counter, or per region of device basis. This is a function of the
implementation and is not controllable, but is discoverable. In a global Epoch
scheme at start of each Epoch all counters are zeroed / deallocated. Counters
are then allocated in a hardware specific manner and accesses counted. At the
completion of the Epoch the counters are compared with a threshold and entries
with a count above a configurable threshold are added to the hotlist. A new
Epoch is then begun with all counters cleared.

In non-global Epoch scheme, when the Epoch of a given counter begins is not
specified. An example might be an Epoch for counter only starting on first
touch to the relevant memory region.  When a local Epoch ends the counter is
compared to the threshold and if appropriate added to the hotlist.

Note, in Epoch Based Operation, the counter in the hotlist entry provides
information on how hot the memory is as the counter for the full Epoch is
provided.

1. Always on Operation
~~~~~~~~~~~~~~~~~~~~~~

In this mode, counters may all be reset before enabling the CHMUI. Then
counters are allocated to particular memory units via an hardware specific
method, perhaps on first touch.  When a counter passes the configurable
hotness threshold an entry is added to the hotlist and that counter is freed
for reuse.

In this scheme the count provided in the hotlist entry is not useful as it will
depend only on the configured threshold.

access_type
-----------

The parameter controls which access are counted::

  1 - Non-TEE read only
  2 - Non-TEE write only
  3 - Non-TEE read and write
  4 - TEE and Non-TEE read only
  5 - TEE and Non-TEE write only
  6 - TEE and Non-tee read and write


TEE here refers to a trusted execution environment, specifically one that
results in the T bit being set in the CXL transactions.


hotness_granual
---------------

Unit size at which tracking is performed.  Must be at least 256 bytes but
hardware may only support some sizes. Expressed as a power of 2. e.g. 12 = 4kiB.
0 selects the smallest size the device supports.

hotness_threshold
-----------------

This is the minimum counter value that must be reached for the unit to count as
hot and be added to the hotlist.

The possible range may be dependent on the unit size as a larger unit size
requires more bits on the hotlist entry leaving fewer available for the hotness
counter.

epoch_multiplier and epoch_scale
--------------------------------

The length of an epoch (in epoch mode) is controlled by these two parameters
with the decoded epoch_scale multiplied by the epoch_multiplier to give the
overall epoch length.

epoch_scale::

  1 - 100 usecs
  2 - 1 msec
  3 - 10 msecs
  4 - 100 msecs
  5 - 1 second

range_base and range_size
-------------------------

Each CHMUI has a
bitmap that controls what Device Physical Address spaces is tracked. Each bit
represents 256MiB of DPA space.

This interface provides a simple base and size in units of 256MiB to configure
this bitmap. The bits in the specified range are set and every other bit that
covers the device's capacity is cleared; base + size may not exceed that
capacity. A size of 0 selects the whole device.

downsampling_factor
-------------------

Hardware may be incapable of counting accesses at full speed or it may be
desirable to count over a longer period during which the counters would
overflow.  This control allows selection of a down sampling factor expressed
as a power of 2 between 1 and 32768, given as the exponent (0 for 1, 1 for 2,
and so on).  Default is minimum supported downsampling factor.

randomized_downsampling
-----------------------

To avoid problems with downsampling when accesses are periodic this option
allows for an implementation defined randomization of the sampling interval,
whilst remaining close to the specified downsampling_factor.

In-kernel clients
=================

An instance that no perf event holds can be used by an in-kernel client of
the driver instead, through the interface in include/cxl/hmu.h. A client
registers with the driver and is told of every instance. It claims an
instance with the configuration staged in the attributes of the instance
device, not with the parameters above (see
Documentation/ABI/testing/sysfs-bus-cxl-hmu), which programs and starts it.
It then reads the hot units as host physical address ranges, by polling or
when the instance's interrupt notifies it, and releases the instance, which
stops it. While a client holds an instance, the instance's owner attribute
shows the client's name and perf_event_open() on its PMU fails with -EBUSY.

Reporting to DAMON
------------------

With CONFIG_CXL_HMU_DAMON the client cxl_hmu_damon reports hot units to
DAMON (see :ref:`Data Attributes Reporting <damon_design_attr_reporting>` in
the DAMON design document). The module is not loaded automatically. It gives
every instance a damon_report attribute::

    # modprobe cxl_hmu_damon
    # cd /sys/bus/cxl/devices/hmu_mem0.0/hmu_mem0.0.0
    # echo 2097152 > unit_size
    # echo 16 > hotness_threshold
    # echo 100000 > epoch_us
    # echo 1 > damon_report
    # cat owner
    damon

The write claims the instance with the staged configuration and starts it,
and fails with the error of the claim: -EBUSY if a perf event or another
client holds the instance, -EINVAL or -EOPNOTSUPP for a staged value it
cannot take. From then on the client reads the hotlist when the instance
interrupts, at half the hotlist or on an overflow, and submits DAMON reports
of type hw_hot for the host physical address ranges of the hot units: ranges
that touch are reported as one, so a report covers hot units and nothing
else. The count of a report is the hotness count of the unit, and ranges are
only reported as one while their counts are within the same power of two;
the report then has the highest of them. Units that touch and differ by more
are reported apart, so a hot set whose units differ in that way from one to
the next makes a report per unit, and a region per unit for the scheme to
walk. Of the units smaller than a page that one read finds on the same page,
only the hottest is reported; reports of the page from different reads add
up as any others do. Of what one read gathered the hottest is submitted
first. An instance is also read poll_ms milliseconds after it was last read,
a module parameter, 100 by default and at least 1: few or large units reach
half the hotlist late, and an instance may have no interrupt, or a vector that
another driver holds unshared. A unit on an interleaved region has one range
for each interleave granule, and these do not touch. Writing 0 stops the
instance and releases it; so do unbinding the driver and unloading the
module.

A device may give an instance the interrupt vector of a CPMU, which the
cxl_pmu driver requests unshared. With cxl_pmu bound first the instance has
no PMU, and is read every poll_ms and not on its interrupt. In the other
order the vector is held shared, for the PMU of the instance from the time
the CHMU driver binds, or else while the instance is started, and cxl_pmu
fails to bind to that CPMU with -EBUSY.

A report is an address range, a count and the time it was submitted. DAMON
keeps a bounded number of them, the newest: what a busy instance reports
beyond that between two looks of DAMON is overwritten, unless a scheme with
a report_made filter has yet to see it. Then DAMON refuses the new report,
as it does while such a scheme keeps as much reported memory as its quota
takes within the window of the filter. The client keeps a refused report,
tries again at least every poll_ms, and reads nothing more from the hotlist
until DAMON has taken it: such a scheme sets the pace at which the instance
is read, and its quota bounds that. The hotlist then fills, the device loses
the hot units it finds and overflows grows, which is expected under a quota
smaller than what the device reports. A unit that stays hot is reported
again and acted on when the quota gets to it; one that the device reports a
single time and loses is not acted on, and neither is one that waited for
longer than the window. Otherwise the client does not know whether anything
uses its reports. The module parameter max_ranges_per_sec, 0 by default for
no limit, bounds how many host physical address ranges an instance is read
for per second, spread over tenths of a second. What is not read waits in
the hotlist, and when that is full the device loses the hot units it finds,
which overflows counts: set it to what the user of the reports can take, for
one the size quota of a DAMON scheme divided by the unit size, and to less
than DAMON's queue holds between two looks. The entries of a read that have
no System RAM behind them, and those that a read that ended in an error did
not hand over, are counted in dropped.

DAMON uses the reports through a scheme of a physical address space context
with a report_made filter of type hw_hot among its core filters: each time
the scheme is applied, the filter matches the address ranges reported within
its window, report_window_ms, and splits the regions of the context at their
boundaries, so the action is applied to the reported ranges and to nothing
else. The monitoring results of the context play no part, and neither do its
regions. The scheme should be applied about once per epoch, and the instance
is read at least every poll_ms. A reported range is offered to the scheme
once: the scheme forgets it when it tried the action on it. While the quota of the
scheme is full, the reported ranges it was not applied to are so kept for
when the quota has room. A range that was
last reported longer ago than the window, ten seconds by default, is not
acted on: the scheme neither collects such a report nor keeps such a range,
so a unit has to stay hot, and be reported again, to be acted on later than
that. DAMON has no threshold of its own for the count: hotness_threshold
alone decides what is reported, every reported range matches, and the count
only decides what a quota that cannot take all of it takes first. Under a
quota the scheme takes the ranges with the highest counts first, by the
power of two the count has reached, and keeps the others for as long as the
window allows. It chooses among what it keeps, which is as much as the quota
takes within the window: the window has to be longer than the reset interval
of the quota, or the ranges are taken in address order, and the longer it
is, the more there is to choose from. The counts of the reports for a range
are added up while it is kept, so a unit that is reported epoch after epoch
without being acted on rises above one that was reported once. That needs
epoch mode: in always-on mode the device gives no valid count, every report
has the configured threshold times the down-sampling factor, and the scheme
takes the ranges in address order unless they are reported more than once
within the window. The reports are host physical addresses in bytes, so the
context keeps the default addr_unit of 1. For example, to promote what the
instance above reports to node 0, at no more than 128 MiB per second, where
the memory of the device is the 1 GiB System RAM range
0x290000000-0x2cfffffff::

    # echo N > /sys/module/damon_stat/parameters/enabled  # if built
    # cd /sys/kernel/mm/damon/admin/kdamonds
    # echo 1 > nr_kdamonds; echo 1 > 0/contexts/nr_contexts
    # cd 0/contexts/0
    # echo paddr > operations
    # echo 1 > targets/nr_targets
    # echo 1 > targets/0/regions/nr_regions
    # echo $((0x290000000)) > targets/0/regions/0/start
    # echo $((0x2d0000000)) > targets/0/regions/0/end
    # echo 100000 > monitoring_attrs/intervals/sample_us
    # echo 100000 > monitoring_attrs/intervals/aggr_us
    # cd schemes
    # echo 1 > nr_schemes
    # cd 0
    # echo migrate_hot > action
    # echo 0 > target_nid
    # echo 18446744073709551615 > access_pattern/sz/max
    # echo 4294967295 > access_pattern/nr_accesses/max
    # echo 4294967295 > access_pattern/age/max
    # echo $((128*1024*1024)) > quotas/bytes
    # echo 1000 > quotas/reset_interval_ms
    # echo 0 > quotas/fail_charge_num
    # echo 1 > quotas/fail_charge_denom
    # echo 1 > core_filters/nr_filters
    # cd core_filters/0
    # echo report_made > type
    # echo hw_hot > filter_report_type
    # echo Y > matching; echo Y > allow
    # echo on > /sys/kernel/mm/damon/admin/kdamonds/0/state

The two fail_charge files make the size quota count the memory that was
migrated. By default a reported range is charged in full, also when nothing
in it could be migrated, for one because the device reported it once more
before it saw the memory go cold. The quota weights stay 0: they do not
apply to reported ranges, which the count orders. With a quota far below
what the instance reports the backlog stays in the hotlist, and the device
loses the hot units it finds meanwhile, which overflows counts.
max_ranges_per_sec is not needed with such a scheme.

Three more attributes of the instance count what the client did since
damon_report was last written 1: damon_ranges_read, the ranges of hot units
read from the instance; damon_reports, the reports DAMON took, ranges that
touch being one report; and damon_held, the times DAMON refused a report.
With the scheme's sz_applied and pgmigrate_success of
/proc/vmstat they follow the hot memory from the device to its new node.

The reports can also be seen in the monitoring results, through a probe
with a report_made filter of type hw_hot: at each sampling interval a region
of the context counts a hit if a report made within the last sampling
interval covers the one address sampled in it (:ref:`Data Attributes-only
Monitoring <damon_design_attrs_only_monitoring>`). That shows where the hot
units are; a scheme that acts on regions with hits acts on whole regions.

Trace events
============

The cxl_hmu trace system has three events. Each starts with the name of the
instance device.

cxl_hmu_hotlist
  One read of the hotlist, by the PMU or by an in-kernel user, including a
  read that found it empty: nr is the number of entries taken,
  counter_width the counter width of the session, and overflowed is 1 if the
  device had reported a hotlist overflow since the previous read.

cxl_hmu_hpa_range
  One contiguous host physical range of a hot unit, as handed to an
  in-kernel client; the PMU reports device physical units and does not emit
  it. unit_id is the unit, hpa and len (in bytes) the range, and
  nr_accesses the count of the hotlist entry in epoch mode or the configured
  threshold in always-on mode, times the down-sampling factor. Ranges are
  page granular, so one can be larger than the unit, and a unit on an
  interleaved region has several. Only a range that is at least partly
  System RAM is reported.

cxl_hmu_read
  One read of the instance by the in-kernel client that holds it, which is
  one batch: client is the client's name, drained the number of entries
  taken off the hotlist, handed the units of those handed to the client
  whole, dropped the entries taken and not handed over (a unit with no
  System RAM behind it has nothing to hand over and is one of them), lost is
  1 if the device lost hot units to an overflow, and err is what ended the
  read: 0, or a negative errno (what the client refused a range with, or
  -ENODEV a memory device that cxl_mem is no longer bound to).
