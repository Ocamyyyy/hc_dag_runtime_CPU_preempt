#ifndef CSA_TYPED_DAG_H
#define CSA_TYPED_DAG_H

#include <stddef.h>
#include <stdint.h>

#define CSA_DAG_BATCHES 4u
#define CSA_DAG_NODE_COUNT 30u
#define CSA_DAG_EDGE_COUNT 32u
#define CSA_DAG_MAX_LINKS 4u
#define CSA_DAG_MAX_BUFFERS 3u

enum csa_node_type {
 CSA_NODE_FFT_BATCH,
 CSA_NODE_M2_BATCH,
 CSA_NODE_LAYOUT_GLOBAL
};

enum csa_stage {
 CSA_STAGE_S2 = 2,
 CSA_STAGE_S3 = 3,
 CSA_STAGE_S4 = 4,
 CSA_STAGE_S5 = 5,
 CSA_STAGE_S6 = 6,
 CSA_STAGE_S7 = 7,
 CSA_STAGE_S8 = 8,
 CSA_STAGE_S9 = 9,
 CSA_STAGE_S10 = 10
};

enum csa_axis {
 CSA_AXIS_COLUMN,
 CSA_AXIS_ROW,
 CSA_AXIS_GLOBAL
};

enum csa_data_format {
 CSA_FMT_COLUMN_2048_IQ16,
 CSA_FMT_ROW_4096_IQ16,
 CSA_FMT_PHASE_Q15_COLUMN_2048,
 CSA_FMT_PHASE_Q15_ROW_4096,
 CSA_FMT_GAIN_U32_COLUMN,
 CSA_FMT_NONE
};

enum csa_buffer_access {
 CSA_BUFFER_READ,
 CSA_BUFFER_WRITE
};

enum csa_capability_state {
 CSA_CAP_UNSUPPORTED,
 CSA_CAP_PLANNED,
 CSA_CAP_AVAILABLE
};

enum csa_fused_prepare {
 CSA_PREP_NONE,
 CSA_PREP_GAIN24_SAT16,
 CSA_PREP_GAIN32_SAT16,
 CSA_PREP_GAIN_PER_COLUMN_SAT16
};

enum csa_buffer_owner {
 CSA_OWNER_FILE,
 CSA_OWNER_CPU,
 CSA_OWNER_BACKEND,
 CSA_OWNER_DEVICE,
 CSA_OWNER_QUARANTINED
};

struct csa_buffer_slice {
 char buffer_id[40];
 enum csa_data_format format;
 enum csa_buffer_access access;
 enum csa_axis axis;
 uint32_t begin;
 uint32_t end; /* exclusive */
 uint64_t byte_offset;
 uint64_t byte_length;
};

struct csa_dag_node {
 char id[24];
 enum csa_node_type type;
 enum csa_stage stage;
 int32_t batch_index; /* -1 for global nodes */
 enum csa_axis axis;
 uint32_t begin;
 uint32_t end; /* exclusive */
 uint32_t frames;
 uint32_t samples_per_frame;
 uint32_t bytes_per_frame;
 uint32_t hardware_function_number;
 char hardware_function_id[48];
 char physical_compatibility[40];
 enum csa_capability_state cpu_capability;
 enum csa_capability_state fpga_capability;
 enum csa_fused_prepare fused_prepare;
 struct csa_buffer_slice inputs[CSA_DAG_MAX_BUFFERS];
 struct csa_buffer_slice outputs[CSA_DAG_MAX_BUFFERS];
 uint8_t input_count;
 uint8_t output_count;
 uint8_t predecessors[CSA_DAG_MAX_LINKS];
 uint8_t predecessor_count;
 uint8_t successors[CSA_DAG_MAX_LINKS];
 uint8_t successor_count;
};

struct csa_typed_dag {
 char schema[32];
 char graph_id[48];
 uint32_t azimuth;
 uint32_t range;
 uint32_t padded_range;
 uint32_t left_pad;
 uint32_t right_pad;
 struct csa_dag_node nodes[CSA_DAG_NODE_COUNT];
 uint32_t node_count;
 uint32_t edge_count;
};

enum csa_backend_kind {
 CSA_BACKEND_CPU,
 CSA_BACKEND_FPGA
};

enum csa_backend_status {
 CSA_EXEC_OK,
 CSA_EXEC_UNSUPPORTED,
 CSA_EXEC_FAILED,
 CSA_EXEC_TIMEOUT,
 CSA_EXEC_CANCELLED,
 CSA_EXEC_QUARANTINED
};

struct csa_backend_buffer {
 const struct csa_buffer_slice *slice;
 void *address;
 size_t bytes;
 enum csa_buffer_owner owner;
};

struct csa_backend_request {
 const struct csa_dag_node *node;
 struct csa_backend_buffer *inputs;
 size_t input_count;
 struct csa_backend_buffer *outputs;
 size_t output_count;
 uint64_t deadline_monotonic_us;
};

struct csa_backend_token {
 uint64_t value;
};

struct csa_backend_result {
 enum csa_backend_status status;
 uint64_t submit_us;
 uint64_t input_prepare_us;
 uint64_t execution_us;
 uint64_t output_finalize_us;
 uint32_t completed_frames;
 uint32_t saturation_i_count;
 uint32_t saturation_q_count;
 char detail[128];
};

struct csa_execution_backend {
 const char *name;
 enum csa_backend_kind kind;
 void *context;
 int (*probe)(void *context);
 int (*supports)(void *context,const struct csa_dag_node *node);
 int (*open)(void *context);
 int (*submit)(void *context,const struct csa_backend_request *request,
               struct csa_backend_token *token);
 int (*wait)(void *context,struct csa_backend_token token,uint64_t deadline_monotonic_us,
             struct csa_backend_result *result);
 int (*cancel)(void *context,struct csa_backend_token token,uint64_t deadline_monotonic_us,
               struct csa_backend_result *result);
 void (*close)(void *context);
};

int csa_typed_dag_build_4batch(struct csa_typed_dag *dag);
int csa_typed_dag_validate(const struct csa_typed_dag *dag,char *error,size_t error_size);
int csa_typed_dag_toposort(const struct csa_typed_dag *dag,uint8_t *order,size_t capacity);
const char *csa_stage_name(enum csa_stage stage);

#endif
