/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * Device-tree description providers: build the SoC's DSDT devices and the
 * tables only the tree can describe (IORT, DBG2, CSRT, PPTT) from a flattened
 * tree, without probing hardware. Nothing here depends on the kernel, so the
 * same sources also build on a host against a DTB.
 */

#ifndef KERNEL_FIRMWARE_ACPI_DT_H
#define KERNEL_FIRMWARE_ACPI_DT_H

#include<stdint.h>
#include<stddef.h>
#include<stdbool.h>
#include<string.h>
#include<errno.h>
#include<defines.h>
#include<libfdt.h>
#include<kernel/firmware/aml-bytes.h>
#include<kernel/firmware/acpi-description.h>
#include<kernel/core/of-match.h>

#ifdef ACPI_DT_HOST
#include<stdio.h>
#define acpi_dt_info(fmt,...) fprintf(stderr,"I %s: " fmt "\n",__func__,##__VA_ARGS__)
#define acpi_dt_warn(fmt,...) fprintf(stderr,"W %s: " fmt "\n",__func__,##__VA_ARGS__)
#define acpi_dt_error(fmt,...) fprintf(stderr,"E %s: " fmt "\n",__func__,##__VA_ARGS__)
#else
#include<kernel/core/log.h>
#define acpi_dt_info(fmt,...) log_debug("%s: " fmt,__func__,##__VA_ARGS__)
#define acpi_dt_warn(fmt,...) log_warn("%s: " fmt,__func__,##__VA_ARGS__)
#define acpi_dt_error(fmt,...) log_error("%s: " fmt,__func__,##__VA_ARGS__)
#endif

#define ACPI_DT_IRQ_EDGE_RISING 0x1
#define ACPI_DT_IRQ_EDGE_FALLING 0x2
#define ACPI_DT_IRQ_LEVEL_HIGH 0x4
#define ACPI_DT_IRQ_LEVEL_LOW 0x8

#define ACPI_NAMESPACE_PATH_MAX 32
#define DSDT_SYSTEM_BUS "\\_SB"
#define DSDT_MAX_TREE_PATH 128
#define DSDT_LPI_LEVEL_PROCESSOR 0
#define DSDT_LPI_LEVEL_CLUSTER 1
#define DSDT_LPI_LEVEL_SYSTEM 2

/* Tree access. Nodes are libfdt offsets; negative means absent. */
extern int acpi_dt_index_build(const void*fdt);
extern void acpi_dt_index_release(void);
extern uint64_t acpi_dt_read_cells(const uint32_t*cells,int count);
extern int acpi_dt_get_reg(const void*fdt,int node,size_t index,uint64_t*base,uint64_t*size);
extern int acpi_dt_get_reg_by_name(const void*fdt,int node,const char*name,uint64_t*base,uint64_t*size);
struct acpi_dt_reserved_region{
	uint64_t base;
	uint64_t size;
	uint64_t align;
};
/* Match a direct /reserved-memory child by name before '@' or by compatible. */
extern bool acpi_dt_find_reserved_region(
	const void*fdt,const char*name,const char*compatible,struct acpi_dt_reserved_region*region
);
extern bool acpi_dt_is_mmio(const void*fdt,int node);
extern bool acpi_dt_address_alias(const void*fdt,int node,const char*name,const char*aliases,int length);
extern int acpi_dt_interrupt_entry(const void*fdt,int node,size_t index,int*controller,const uint32_t**cells,int*count);
extern int acpi_dt_get_interrupt(const void*fdt,int node,size_t index,uint32_t*gsi,uint32_t*flags);
extern int acpi_dt_resolve_interrupt(const void*fdt,int controller,const uint32_t*cells,int count,uint32_t*gsi,uint32_t*flags);
extern size_t acpi_dt_interrupt_count(const void*fdt,int node);
extern bool acpi_dt_is_pci_host_bridge(const void*fdt,int node);
extern bool acpi_dt_is_enabled(const void*fdt,int node);
extern int acpi_dt_parent(const void*fdt,int node);
extern int acpi_dt_node_by_phandle(const void*fdt,uint32_t phandle);
extern bool acpi_dt_compatible_contains(const void*fdt,int node,const char*fragment);
extern bool acpi_dt_is_coherent(const void*fdt,int node);
extern bool acpi_dt_is_compatible(const void*fdt,int node,const char*compatible);
extern const char*acpi_dt_compatible(const void*fdt,int node,int*length);
extern int acpi_dt_find_compatible(const void*fdt,const char*compatible);
extern int acpi_dt_next_compatible(const void*fdt,int after,const char*compatible);
extern const uint32_t*acpi_dt_gpio_cells(const void*fdt,int node,const char*name,const char*vendor);
extern const uint32_t*acpi_dt_gpio_at(const void*fdt,int node,const char*name,uint32_t index);
extern const void*acpi_dt_getprop(const void*fdt,int node,const char*name,int*length);
extern size_t acpi_dt_downstream_aliases(const void*fdt,int node,const char*list,int length,const char**upstream,size_t max);
extern size_t acpi_dt_iommu_sources(const void*fdt,int node,int*sources,size_t max);
extern const char*acpi_dt_property_name(const void*fdt,int node,const char*name);
extern void acpi_dt_downstream_reg(const void*fdt,int node,size_t index,uint64_t*base,uint64_t*size);
extern int acpi_dt_get_integer(const void*fdt,int node,const char*name,uint64_t*value);
extern int acpi_dt_node_by_alias(const void*fdt,const char*alias);
extern int acpi_dt_stdout_node(const void*fdt,const char**options);

/* A device the machine description hangs on a live node: @node is in @blob, @parent in the tree. */
typedef struct acpi_dt_described_child{
	const void*blob;
	int node;
	int parent;
}acpi_dt_described_child;
extern bool acpi_dt_described_serdev(const void*fdt,const char*compatible,acpi_dt_described_child*result);
/* The live node one of its path properties names. */
extern int acpi_dt_described_reference(const void*fdt,const acpi_dt_described_child*child,const char*property);
/* The section at @path of the machine description, in @blob, if its compatible list names the live @node; negative if not. */
extern int acpi_dt_described_section(const void*fdt,int node,const char*path,const void**blob);
/* Whether the selected machine description has a section at path, for any controller. */
extern bool acpi_dt_describes(const void*fdt,const char*path);
/* Tests use their own packed descriptions; NULL goes back to the embedded ones. */
typedef struct acpi_dt_machine_pack{
	const void*data;
	size_t size;
}acpi_dt_machine_pack;
extern void acpi_dt_set_machine_pack(const acpi_dt_machine_pack*pack);
/* One 32-bit number an entry in @blob states: ENOENT when it does not, EINVAL when the property is not one cell. */
extern int acpi_dt_described_number(const void*blob,int node,const char*property,uint32_t*value);
/* A panel's size in millimetres, from its node or the machine description. */
extern bool acpi_dt_panel_size(const void*fdt,int panel,uint64_t*width,uint64_t*height);

/* DT node to ACPI path, recorded as each device is published. */
typedef struct acpi_namespace_entry{
	int node;
	char path[ACPI_NAMESPACE_PATH_MAX];
}acpi_namespace_entry;

typedef struct acpi_namespace{
	acpi_namespace_entry*entries;
	size_t count;
	size_t capacity;
}acpi_namespace;

extern void acpi_namespace_init(acpi_namespace*namespace);
extern void acpi_namespace_free(acpi_namespace*namespace);
/* Pads each segment to four characters, as the interpreter names them. */
extern int acpi_namespace_record(acpi_namespace*namespace,int node,const char*scope,const char*name);
extern int acpi_namespace_record_verbatim(acpi_namespace*namespace,int node,const char*scope,const char*name);
extern const char*acpi_namespace_lookup(const acpi_namespace*namespace,int node);

/* Processor topology from /cpus and cpu-map. */
#define ACPI_MAX_CLUSTERS 8

typedef struct acpi_dt_core{
	int node;
	uint32_t uid;
	uint64_t mpidr;
	uint32_t cluster;
	bool enabled;
}acpi_dt_core;

typedef struct acpi_dt_cluster{
	int node;
	uint32_t core_count;
}acpi_dt_cluster;

typedef struct acpi_dt_topology{
	acpi_dt_core*cores;
	size_t core_count;
	acpi_dt_cluster clusters[ACPI_MAX_CLUSTERS];
	size_t cluster_count;
}acpi_dt_topology;

extern int acpi_dt_topology_read(const void*fdt,acpi_dt_topology*topology);
extern void acpi_dt_topology_free(acpi_dt_topology*topology);
extern size_t acpi_dt_topology_enabled(const acpi_dt_topology*topology);

typedef struct acpi_dt_console{
	int node;
	const char*options;
	uint16_t type;
	uint64_t base;
	uint64_t size;
	uint32_t gsi;
	bool has_interrupt;
}acpi_dt_console;

typedef struct acpi_dt_line{
	uint32_t baud;
	bool rts_cts;
}acpi_dt_line;

extern int acpi_dt_find_console(const void*fdt,acpi_dt_console*console);
extern bool acpi_dt_parse_line(const char*options,acpi_dt_line*line);

/* DBG2 debug ports, serial ports first. */
#define DBG2_MAX_WINDOWS 2
#define DBG2_MAX_PORTS 8
#define DBG2_NO_NAMESPACE_OBJECT "."
#define DBG2_PORT_SERIAL 0x8000
#define DBG2_PORT_USB 0x8001

typedef struct acpi_dt_dbg2_port{
	uint16_t type;
	uint16_t subtype;
	size_t windows;
	uint64_t base[DBG2_MAX_WINDOWS];
	uint32_t size[DBG2_MAX_WINDOWS];
	const char*name;
	/* Must remain valid until the table is generated. */
	const void*oem_data;
	uint16_t oem_size;
}acpi_dt_dbg2_port;

typedef struct acpi_dt_dbg2_ports{
	acpi_dt_dbg2_port entries[DBG2_MAX_PORTS];
	char names[DBG2_MAX_PORTS][ACPI_NAMESPACE_PATH_MAX];
	size_t count;
}acpi_dt_dbg2_ports;

extern void acpi_dt_dbg2_record(acpi_dt_dbg2_ports*ports,const acpi_dt_dbg2_port*port);

typedef struct acpi_dt_timer{
	bool found;
	uint32_t gsi[4];
	uint32_t flags[4];
}acpi_dt_timer;

typedef struct acpi_dt_psci{
	bool found;
	bool hvc;
}acpi_dt_psci;

#define ACPI_PCIE_MAX 8
#define PCIE_BYTES_PER_BUS 0x100000ULL
#define PCIE_QPPX_NAME "QPPX"
#define PCIE_QPPX_PATH "\\_SB.QPPX"

typedef struct acpi_dt_pcie_bridge{
	int node;
	uint32_t segment;
	uint64_t ecam;
	uint32_t first_bus;
	uint32_t last_bus;
	uint64_t memory_base;
	uint64_t memory_size;
	uint64_t prefetch_base;
	uint64_t prefetch_size;
	bool coherent;
	bool from_firmware;
	bool powered;
}acpi_dt_pcie_bridge;

typedef struct acpi_dt_pcie{
	acpi_dt_pcie_bridge entries[ACPI_PCIE_MAX];
	size_t count;
}acpi_dt_pcie;

#define ACPI_SMMU_MAX 8
#define ACPI_SMMU_CELLS_MAX 2
#define ACPI_SMMU_UNMAPPED_MAX 4

typedef struct acpi_dt_smmu{
	int node;
	uint32_t phandle;
	uint64_t iommu_cells;
	uint64_t base;
	uint64_t span;
	uint32_t model;
	uint32_t global_count;
	uint32_t context_count;
	bool coherent_walk;
}acpi_dt_smmu;

typedef struct acpi_dt_smmus{
	acpi_dt_smmu entries[ACPI_SMMU_MAX];
	size_t count;
	size_t published;
	const char*unmapped[ACPI_SMMU_UNMAPPED_MAX];
	size_t unmapped_count;
}acpi_dt_smmus;

#define ACPI_COOLING_MAX 8

typedef struct acpi_dt_cooling{
	const char*paths[ACPI_COOLING_MAX];
	size_t count;
}acpi_dt_cooling;

/* A root bridge as the PCIe firmware configured it. */
typedef struct acpi_dt_pcie_root{
	uint32_t segment;
	uint64_t ecam;
	uint32_t first_bus;
	uint32_t bus_count;
	uint64_t memory_base;
	uint64_t memory_size;
	uint64_t prefetch_base;
	uint64_t prefetch_size;
}acpi_dt_pcie_root;

/* What firmware would know that the tree does not; any hook may be NULL. */
typedef struct acpi_dt_services{
	/* Physical address of the SMEM socinfo item. */
	int(*socinfo)(void*context,uint64_t*address);
	int(*chip_family)(void*context,uint32_t*family);
	int(*chip_version)(void*context,uint32_t*version);
	/* Raw boot device value of the SharedImemBootCfgVal variable. */
	int(*boot_device)(void*context,uint32_t*flash);
	/* Version and features of the SPMI arbiter whose core is at @core. */
	int(*spmi_arbiter)(void*context,uint64_t core,uint32_t*version,uint32_t*features);
	/* One zeroed reserved page below 4 GiB the next OS shares with firmware. */
	int(*reserve_page)(void*context,uint64_t*address);
	/* Up to @capacity root bridges the PCIe firmware brought up. Fails only
	 * when there is no PCIe firmware; a bridge it cannot read ends the list. */
	int(*pcie_bridges)(void*context,acpi_dt_pcie_root*bridges,size_t capacity,size_t*count);
	/* The system level cache all clusters share. */
	int(*system_cache)(void*context,uint64_t*bytes,unsigned*ways);
	/* Whether the running system found a node's hardware not fitted, as a shared vendor tree lists such. */
	bool(*absent)(void*context,int node);
	/* Check platform claims outside the DT AML and, for shared RAM, EFI ownership. */
	int(*check_memory)(void*context,uint64_t base,uint64_t length,bool reserved);
	void*context;
}acpi_dt_services;

typedef struct acpi_dt_owner{
	const of_match*matches;
	const driver_acpi_ops*ops;
	bool describe_only;
}acpi_dt_owner;

typedef struct acpi_dt_claim{
	int node;
	const driver_acpi_ops*ops;
}acpi_dt_claim;

typedef struct acpi_dt_resource{
	int owner_node,node;
	void(*describe)(aml_bytes*scope,struct acpi_dt_context*context,int node,size_t index);
	size_t index;
}acpi_dt_resource;

typedef struct acpi_dt_context{
	const void*fdt;
	bool has_console;
	acpi_dt_console console;
	acpi_namespace namespace;
	acpi_dt_topology topology;
	aml_bytes devices;
	/* \_SB._INI: several drivers contribute, the scope holds one method. */
	aml_bytes system_init;
	acpi_dt_dbg2_ports dbg2;
	acpi_dt_timer timer;
	acpi_dt_psci psci;
	acpi_dt_pcie pcie;
	acpi_dt_smmus smmus;
	acpi_dt_cooling cooling;
	const struct csrt_platform*csrt;
	size_t tree_hardware_ids;
	acpi_dt_services services;
	acpi_dt_claim*claims;
	size_t claim_count;
	acpi_dt_owner*owners;
	size_t owner_count;
	acpi_dt_resource*resources;
	size_t resource_count;
#ifdef CONFIG_VIDEO_QCOM_CAMSS_PEP
	struct dsdt_camera_plan*camera_plan;
#endif
}acpi_dt_context;

#ifdef ACPI_DT_HOST
#define ACPI_DRIVER_HOST(ops,table,only) \
	extern const driver_acpi_ops ops; \
	static const acpi_dt_owner host_##table##_##ops \
	__attribute__((used,section("acpi_drivers"),aligned(sizeof(void*))))={table,&ops,only}
#else
#define ACPI_DRIVER_HOST(ops,table,only)
#endif

extern void acpi_dt_common_begin(aml_bytes*scope,acpi_dt_context*context);
extern void acpi_dt_cpu_begin(aml_bytes*scope,acpi_dt_context*context);
extern int acpi_dt_collect_ops(const driver_acpi_ops***result,size_t*count);
extern int acpi_dt_collect_owners(acpi_dt_owner**result,size_t*count);
extern int acpi_dt_next_owned(acpi_dt_context*context,const driver_acpi_ops*ops,int after);
extern int acpi_dt_next_matching(acpi_dt_context*context,const driver_acpi_ops*ops,int after);
/* Referencing owners schedule resources at their original tree position. */
extern int acpi_dt_schedule_resource(acpi_dt_context*context,const acpi_dt_resource*resource);
extern int acpi_dt_services_init(acpi_dt_services*services);
extern int acpi_dt_collect_objects(acpi_dt_context*context,acpi_description_builder*builder,acpi_object_kind kind);

/* Whole description: context setup, every driver, \_SB._INI. */
extern int acpi_dt_context_create(acpi_dt_context*context,const void*fdt,const acpi_dt_services*services);
extern void acpi_dt_context_destroy(acpi_dt_context*context);
extern void acpi_dt_run_drivers(acpi_dt_context*context);

/* Tables built from the context once the drivers have run. A NULL result
 * with ENODEV means the tree has nothing to put in that table. */
typedef struct acpi_dt_table{
	char signature[4];
	uint8_t revision;
	/* Payload after the common 36-byte header. */
	uint8_t*data;
	size_t size;
}acpi_dt_table;

extern int acpi_dt_build_dsdt(acpi_dt_context*context,aml_bytes*body);
extern int acpi_dt_build_iort(acpi_dt_context*context,acpi_dt_table*table);
extern int acpi_dt_build_pptt(acpi_dt_context*context,acpi_dt_table*table);
extern int acpi_dt_build_dbg2(acpi_dt_context*context,acpi_dt_table*table);
extern int acpi_dt_build_csrt(acpi_dt_context*context,acpi_dt_table*table);

/* DSDT helpers shared by the drivers. */
typedef struct dsdt_hid{
	char text[9];
}dsdt_hid;
/* The _HID this SoC's drivers bind to for the block SM8750 names @hid. */
extern dsdt_hid dsdt_soc_hid(const void*fdt,const char*hid);
extern bool dsdt_device_name(char*name,const char*prefix,const char*shorter,size_t index);
extern int dsdt_add_dt_resources(aml_bytes*resources,const void*fdt,int node);
extern int dsdt_add_registers(aml_bytes*resources,const void*fdt,int node);
extern int dsdt_add_register_span(aml_bytes*resources,const void*fdt,int node);
extern int dsdt_add_interrupts(aml_bytes*resources,const void*fdt,int node);
extern bool dsdt_add_processor_lpi(aml_bytes*body,acpi_dt_context*context,int cpu,size_t cluster,size_t seat);
extern bool dsdt_add_container_lpi(aml_bytes*body,acpi_dt_context*context,int cpu,uint32_t level,size_t cluster);
/* A method without arguments that returns @value. */
extern void dsdt_add_integer_method(aml_bytes*device,const char*name,uint64_t value);
extern void dsdt_add_tree_path(aml_bytes*device,const void*fdt,int node);
extern void dsdt_add_coherency(aml_bytes*device,const void*fdt,int node);
extern void dsdt_add_dependency(aml_bytes*device,const char*path);
extern void dsdt_add_dependencies(aml_bytes*device,const char*const*paths,size_t count);
extern void dsdt_add_properties(aml_bytes*device,const aml_bytes*properties,size_t count);
extern bool dsdt_add_reserved_region_property(
	aml_bytes*properties,const void*fdt,const char*key,const char*name,const char*compatible
);
extern size_t dsdt_add_standard_properties(aml_bytes*properties,const void*fdt,int node);
extern void dsdt_add_device_properties(aml_bytes*device,const void*fdt,int node);
extern void dsdt_add_device_properties_ex(aml_bytes*device,const void*fdt,int node,const aml_bytes*extra,size_t extra_count);
extern void dsdt_add_device_properties_full(
	aml_bytes*device,const void*fdt,int node,const aml_bytes*extra,size_t extra_count,
	const aml_bytes*children,size_t child_count
);
extern size_t dsdt_add_child_nodes(aml_bytes*device,aml_bytes*links,const void*fdt,int node);
extern bool dsdt_add_reference_property(aml_bytes*property,acpi_dt_context*context,int node,const char*name,const char*cells);
extern bool dsdt_add_tree_property(aml_bytes*property,const void*fdt,int node,const char*name);
extern bool dsdt_add_cells_property(aml_bytes*property,const void*fdt,int node,const char*name);
extern bool dsdt_add_gpio_property(
	aml_bytes*resources,aml_bytes*property,acpi_dt_context*context,int node,
	const char*name,const char*self,size_t index
);
extern void dsdt_add_tree_compatible_id(aml_bytes*device);
extern void dsdt_add_compatible_ids(aml_bytes*device,const char*first);
extern void dsdt_add_tree_hardware_id(aml_bytes*device,acpi_dt_context*context);
extern void dsdt_add_tree_only_status(aml_bytes*device);
extern bool dsdt_add_resource_device(aml_bytes*scope,acpi_dt_context*context,int node,const char*name);

typedef struct dsdt_serial_bus_part{
	const char*part;
	const char*hid;
	const char*cid;
}dsdt_serial_bus_part;

extern bool dsdt_add_serial_bus_controller(
	aml_bytes*scope,acpi_dt_context*context,int node,size_t index,const char*prefix,
	const char*shorter,const dsdt_serial_bus_part*parts,size_t part_count
);
extern void dsdt_report_serial_bus(const char*prefix,size_t found,size_t published);

#endif
