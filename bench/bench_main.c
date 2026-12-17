#define _POSIX_C_SOURCE 200809L

#include "bench_common.h"

#include <ctype.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    BenchWorkload id;
    const char*   code;
    const char*   title;
    const char*   dataset_file;
} WorkloadSpec;

static const WorkloadSpec g_workloads[WL_COUNT] = {
    { WL_W1_FULL_PARSE,        "w1",  "Full Parse & Count",         "api_events.json"    },
    { WL_W2_SELECTIVE_EXTRACT, "w2",  "Selective Extract (3 cols)", "api_events.json"    },
    { WL_W3_PATH_LOOKUP,       "w3",  "Deep Path Lookup",           "deep_nested.json"   },
    { WL_W4A_NUMBERS_SKIP,     "w4a", "Numbers Skip (Lazy)",        "numbers_heavy.json" },
    { WL_W4B_NUMBERS_SUM,      "w4b", "Numbers Sum (f64)",          "numbers_heavy.json" },
    { WL_W5_STRINGS_DECODE,    "w5",  "Strings Decode & Escapes",   "strings_heavy.json" },
    { WL_W6_JSONL_EXTRACT,     "w6",  "JSONL 1-Pass Filter+Extract","logs.jsonl"         },
};

typedef struct {
    char*  data;
    size_t len;
} PaddedBuffer;

typedef struct {
    const BenchAdapter* adapter;
    BenchWorkload       workload;
    size_t              bytes;
    int                 iters;
    double              min_ms;
    double              median_ms;
    double              p95_ms;
    double              peak_mb_s;
    double              median_mb_s;
    BenchResult         result;
    int                 verified;
} BenchRecord;

static double now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

static int cmp_double(const void* a, const void* b) {
    double da = *(const double*)a;
    double db = *(const double*)b;
    return (da < db) ? -1 : (da > db ? 1 : 0);
}

static int load_padded_file(const char* path, PaddedBuffer* out) {
    out->data = NULL;
    out->len = 0;

    FILE* fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "Error: cannot open dataset file: %s\n", path);
        return 0;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return 0;
    }
    long sz = ftell(fp);
    if (sz < 0) {
        fclose(fp);
        return 0;
    }
    rewind(fp);

    size_t len = (size_t)sz;
    char* buf = (char*)malloc(len + FJ_BENCH_PADDING);
    if (!buf) {
        fclose(fp);
        return 0;
    }
    if (len > 0 && fread(buf, 1, len, fp) != len) {
        free(buf);
        fclose(fp);
        return 0;
    }
    memset(buf + len, 0, FJ_BENCH_PADDING);
    fclose(fp);

    out->data = buf;
    out->len = len;
    return 1;
}

static uint32_t read_deep_target_index(const char* data_dir) {
    char meta_path[1024];
    snprintf(meta_path, sizeof(meta_path), "%s/dataset_meta.json", data_dir);

    PaddedBuffer meta;
    if (!load_padded_file(meta_path, &meta)) {
        return 100; // default preset fallback
    }

    uint32_t idx = 100;
    const char* key = strstr(meta.data, "\"deep_target_index\"");
    if (key) {
        const char* colon = strchr(key, ':');
        if (colon) {
            const char* p = colon + 1;
            while (*p && isspace((unsigned char)*p)) p++;
            unsigned long v = strtoul(p, NULL, 10);
            idx = (uint32_t)v;
        }
    }
    free(meta.data);
    return idx;
}

static bool filter_matches(const char* csv_filter, const char* token) {
    if (!csv_filter || csv_filter[0] == '\0') {
        return true;
    }
    size_t tlen = strlen(token);
    const char* p = csv_filter;
    while (*p) {
        const char* comma = strchr(p, ',');
        size_t slen = comma ? (size_t)(comma - p) : strlen(p);
        if (slen == tlen && memcmp(p, token, tlen) == 0) {
            return true;
        }
        if (!comma) break;
        p = comma + 1;
    }
    return false;
}

static bool results_match(const BenchResult* ref, const BenchResult* cur) {
    if (!ref->ok || !cur->ok) return false;
    if (ref->count != cur->count) return false;
    if (ref->hash != cur->hash) return false;
    double diff = fabs(ref->fsum - cur->fsum);
    double scale = fabs(ref->fsum) > 1.0 ? fabs(ref->fsum) : 1.0;
    if (diff > 1e-9 * scale) return false;
    return true;
}

static void write_json_str(FILE* fp, const char* s) {
    fputc('"', fp);
    for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
        if (*p == '"' || *p == '\\') {
            fputc('\\', fp);
        }
        fputc(*p, fp);
    }
    fputc('"', fp);
}

static void write_json_report(const char* path,
                              const char* data_dir,
                              const BenchRecord* records,
                              size_t record_count) {
    FILE* fp = fopen(path, "w");
    if (!fp) {
        fprintf(stderr, "Error: cannot write JSON report: %s\n", path);
        return;
    }

    fprintf(fp, "{\n");
    fprintf(fp, "  \"schema\": \"fastjson-bench\",\n");
    fprintf(fp, "  \"schema_version\": 1,\n");
    fprintf(fp, "  \"data_dir\": ");
    write_json_str(fp, data_dir);
    fprintf(fp, ",\n  \"results\": [\n");

    for (size_t i = 0; i < record_count; i++) {
        const BenchRecord* r = &records[i];
        const WorkloadSpec* ws = &g_workloads[r->workload];
        fprintf(fp, "    {\n");
        fprintf(fp, "      \"workload\": ");
        write_json_str(fp, ws->code);
        fprintf(fp, ",\n      \"workload_title\": ");
        write_json_str(fp, ws->title);
        fprintf(fp, ",\n      \"dataset\": ");
        write_json_str(fp, ws->dataset_file);
        fprintf(fp, ",\n      \"bytes\": %zu,\n", r->bytes);
        fprintf(fp, "      \"adapter\": ");
        write_json_str(fp, r->adapter->name);
        fprintf(fp, ",\n      \"lang\": ");
        write_json_str(fp, r->adapter->lang);
        fprintf(fp, ",\n      \"model\": ");
        write_json_str(fp, r->adapter->model);
        fprintf(fp, ",\n      \"mutates_input\": %s,\n", r->adapter->mutates_input ? "true" : "false");
        fprintf(fp, "      \"iters\": %d,\n", r->iters);
        fprintf(fp, "      \"min_ms\": %.4f,\n", r->min_ms);
        fprintf(fp, "      \"median_ms\": %.4f,\n", r->median_ms);
        fprintf(fp, "      \"p95_ms\": %.4f,\n", r->p95_ms);
        fprintf(fp, "      \"peak_mb_s\": %.2f,\n", r->peak_mb_s);
        fprintf(fp, "      \"median_mb_s\": %.2f,\n", r->median_mb_s);
        fprintf(fp, "      \"count\": %llu,\n", (unsigned long long)r->result.count);
        fprintf(fp, "      \"hash\": \"%016llx\",\n", (unsigned long long)r->result.hash);
        fprintf(fp, "      \"fsum\": %.6f,\n", r->result.fsum);
        fprintf(fp, "      \"verified\": %s\n", r->verified ? "true" : "false");
        fprintf(fp, "    }%s\n", (i + 1 < record_count) ? "," : "");
    }

    fprintf(fp, "  ]\n}\n");
    fclose(fp);
}

static void print_usage(const char* prog) {
    fprintf(stderr,
            "Usage: %s [options]\n"
            "  --data-dir DIR       Dataset directory (default: bench/data)\n"
            "  --json-out PATH      Write JSON results to PATH\n"
            "  --workload LIST      Comma-separated workloads (w1,w2,w3,w4a,w4b,w5,w6)\n"
            "  --adapter LIST       Comma-separated adapters\n"
            "  --min-iters N        Minimum measured iterations (default: 5)\n"
            "  --max-iters N        Maximum measured iterations (default: 40)\n"
            "  --target-sec SEC     Target measurement window per case (default: 0.40)\n",
            prog);
}

int main(int argc, char** argv) {
    const char* data_dir = "bench/data";
    const char* json_out = NULL;
    const char* wl_filter = NULL;
    const char* adapter_filter = NULL;
    int min_iters = 5;
    int max_iters = 40;
    double target_sec = 0.40;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--data-dir") == 0 && i + 1 < argc) {
            data_dir = argv[++i];
        } else if (strcmp(argv[i], "--json-out") == 0 && i + 1 < argc) {
            json_out = argv[++i];
        } else if (strcmp(argv[i], "--workload") == 0 && i + 1 < argc) {
            wl_filter = argv[++i];
        } else if (strcmp(argv[i], "--adapter") == 0 && i + 1 < argc) {
            adapter_filter = argv[++i];
        } else if (strcmp(argv[i], "--min-iters") == 0 && i + 1 < argc) {
            min_iters = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--max-iters") == 0 && i + 1 < argc) {
            max_iters = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--target-sec") == 0 && i + 1 < argc) {
            target_sec = atof(argv[++i]);
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        }
    }

    if (min_iters < 1) min_iters = 1;
    if (max_iters < min_iters) max_iters = min_iters;

    // Collect enabled adapters
    const BenchAdapter* adapters[16];
    int adapter_count = 0;

#ifdef BENCH_HAS_FASTJSON
    adapters[adapter_count++] = bench_adapter_fastjson_fast();
    adapters[adapter_count++] = bench_adapter_fastjson_strict();
#endif
#ifdef BENCH_HAS_SIMDJSON
    adapters[adapter_count++] = bench_adapter_simdjson_ondemand();
    adapters[adapter_count++] = bench_adapter_simdjson_dom();
#endif
#ifdef BENCH_HAS_YYJSON
    adapters[adapter_count++] = bench_adapter_yyjson();
    adapters[adapter_count++] = bench_adapter_yyjson_insitu();
#endif
#ifdef BENCH_HAS_RAPIDJSON
    adapters[adapter_count++] = bench_adapter_rapidjson();
    adapters[adapter_count++] = bench_adapter_rapidjson_insitu();
#endif
#ifdef BENCH_HAS_CJSON
    adapters[adapter_count++] = bench_adapter_cjson();
#endif
#ifdef BENCH_HAS_NLOHMANN
    adapters[adapter_count++] = bench_adapter_nlohmann();
#endif

    if (adapter_count == 0) {
        fprintf(stderr, "Error: no benchmark adapters compiled in.\n");
        return 1;
    }

    // Filter adapters if requested
    const BenchAdapter* active_adapters[16];
    int active_adapter_count = 0;
    for (int i = 0; i < adapter_count; i++) {
        if (filter_matches(adapter_filter, adapters[i]->name)) {
            active_adapters[active_adapter_count++] = adapters[i];
        }
    }
    if (active_adapter_count == 0) {
        fprintf(stderr, "Error: no adapters matched filter '%s'\n", adapter_filter);
        return 1;
    }

    // Prepare context
    uint32_t target_idx = read_deep_target_index(data_dir);
    char target_ptr_buf[64];
    snprintf(target_ptr_buf, sizeof(target_ptr_buf), "/buckets/%u/nested/target", target_idx);
    BenchContext ctx;
    ctx.deep_target_index = target_idx;
    ctx.deep_target_pointer = target_ptr_buf;
    ctx.deep_target_pointer_len = strlen(target_ptr_buf);

    // Initialize adapter states
    void* states[16];
    for (int i = 0; i < active_adapter_count; i++) {
        states[i] = active_adapters[i]->create();
        if (!states[i]) {
            fprintf(stderr, "Error: failed to initialize adapter %s\n", active_adapters[i]->name);
            return 1;
        }
    }

    BenchRecord records[WL_COUNT * 16];
    size_t record_count = 0;
    double* samples_ms = (double*)malloc(sizeof(double) * (size_t)max_iters);
    if (!samples_ms) return 1;

    int any_mismatch = 0;

    printf("fastjson Benchmark Harness (target_sec=%.2fs, iters=%d..%d, data=%s)\n",
           target_sec, min_iters, max_iters, data_dir);
    printf("Adapters (%d):", active_adapter_count);
    for (int i = 0; i < active_adapter_count; i++) {
        printf(" %s", active_adapters[i]->name);
    }
    printf("\n\n");

    for (int w = 0; w < WL_COUNT; w++) {
        const WorkloadSpec* ws = &g_workloads[w];
        if (!filter_matches(wl_filter, ws->code)) {
            continue;
        }

        char file_path[1024];
        snprintf(file_path, sizeof(file_path), "%s/%s", data_dir, ws->dataset_file);

        PaddedBuffer clean_buf;
        if (!load_padded_file(file_path, &clean_buf)) {
            free(samples_ms);
            return 1;
        }

        char* work_buf = (char*)malloc(clean_buf.len + FJ_BENCH_PADDING);
        if (!work_buf) {
            free(clean_buf.data);
            free(samples_ms);
            return 1;
        }

        printf("=== [%s] %s (%s, %.2f MiB) ===\n",
               ws->code, ws->title, ws->dataset_file, (double)clean_buf.len / (1024.0 * 1024.0));
        printf("%-18s %-14s %9s %9s %9s %11s %11s %6s %4s\n",
               "Adapter", "Model", "Min(ms)", "Med(ms)", "P95(ms)", "Peak(MB/s)", "Med(MB/s)", "Iters", "Chk");

        BenchResult ref_result = {0, 0, 0.0, 0};
        bool has_ref = false;

        for (int a = 0; a < active_adapter_count; a++) {
            const BenchAdapter* ad = active_adapters[a];

            // 1. Verification / initial warmup run
            char* run_buf = clean_buf.data;
            if (ad->mutates_input) {
                memcpy(work_buf, clean_buf.data, clean_buf.len + FJ_BENCH_PADDING);
                run_buf = work_buf;
            }
            double t0 = now_ns();
            BenchResult res = ad->run(states[a], ws->id, run_buf, clean_buf.len, &ctx);
            double first_ms = (now_ns() - t0) / 1e6;

            int verified = 0;
            if (!res.ok) {
                fprintf(stderr, "ERROR: adapter %s failed on workload %s\n", ad->name, ws->code);
                any_mismatch = 1;
            } else if (!has_ref) {
                ref_result = res;
                has_ref = true;
                verified = 1;
            } else if (results_match(&ref_result, &res)) {
                verified = 1;
            } else {
                fprintf(stderr,
                        "CHECKSUM MISMATCH on %s (%s vs ref):\n"
                        "  ref: count=%llu hash=%016llx fsum=%.9f\n"
                        "  cur: count=%llu hash=%016llx fsum=%.9f\n",
                        ws->code, ad->name,
                        (unsigned long long)ref_result.count, (unsigned long long)ref_result.hash, ref_result.fsum,
                        (unsigned long long)res.count, (unsigned long long)res.hash, res.fsum);
                any_mismatch = 1;
            }

            // Additional warmup if fast enough
            int extra_warmups = (first_ms < 80.0) ? 2 : 0;
            for (int wu = 0; wu < extra_warmups; wu++) {
                if (ad->mutates_input) {
                    memcpy(work_buf, clean_buf.data, clean_buf.len + FJ_BENCH_PADDING);
                }
                BenchResult wr = ad->run(states[a], ws->id, run_buf, clean_buf.len, &ctx);
                if (!wr.ok) any_mismatch = 1;
            }

            // 2. Timed iterations
            int iters = 0;
            double total_measured_sec = 0.0;
            while (iters < max_iters && (iters < min_iters || total_measured_sec < target_sec)) {
                if (ad->mutates_input) {
                    memcpy(work_buf, clean_buf.data, clean_buf.len + FJ_BENCH_PADDING);
                }
                double s0 = now_ns();
                BenchResult ir = ad->run(states[a], ws->id, run_buf, clean_buf.len, &ctx);
                double elapsed_ms = (now_ns() - s0) / 1e6;
                if (!ir.ok) any_mismatch = 1;

                samples_ms[iters++] = elapsed_ms;
                total_measured_sec += elapsed_ms / 1000.0;

                // Prevent very slow baselines from running excessively long
                if (iters >= 3 && total_measured_sec > target_sec * 3.0) {
                    break;
                }
            }

            qsort(samples_ms, (size_t)iters, sizeof(double), cmp_double);
            double min_ms = samples_ms[0];
            double median_ms = (iters % 2 == 1)
                ? samples_ms[iters / 2]
                : 0.5 * (samples_ms[iters / 2 - 1] + samples_ms[iters / 2]);
            int p95_idx = (int)ceil(0.95 * (double)iters) - 1;
            if (p95_idx < 0) p95_idx = 0;
            if (p95_idx >= iters) p95_idx = iters - 1;
            double p95_ms = samples_ms[p95_idx];

            double mb = (double)clean_buf.len / 1e6; // decimal MB/s (1000 MB/s = 1 GB/s)
            double peak_mb_s = (min_ms > 0.0) ? (mb / (min_ms / 1000.0)) : 0.0;
            double median_mb_s = (median_ms > 0.0) ? (mb / (median_ms / 1000.0)) : 0.0;

            printf("%-18s %-14s %9.3f %9.3f %9.3f %11.1f %11.1f %6d %4s\n",
                   ad->name, ad->model, min_ms, median_ms, p95_ms,
                   peak_mb_s, median_mb_s, iters, verified ? "OK" : "FAIL");

            BenchRecord rec;
            rec.adapter = ad;
            rec.workload = ws->id;
            rec.bytes = clean_buf.len;
            rec.iters = iters;
            rec.min_ms = min_ms;
            rec.median_ms = median_ms;
            rec.p95_ms = p95_ms;
            rec.peak_mb_s = peak_mb_s;
            rec.median_mb_s = median_mb_s;
            rec.result = res;
            rec.verified = verified;
            records[record_count++] = rec;
        }
        printf("\n");

        free(work_buf);
        free(clean_buf.data);
    }

    if (json_out) {
        write_json_report(json_out, data_dir, records, record_count);
        printf("Saved JSON benchmark report -> %s\n", json_out);
    }

    for (int i = 0; i < active_adapter_count; i++) {
        active_adapters[i]->destroy(states[i]);
    }
    free(samples_ms);

    if (any_mismatch) {
        fprintf(stderr, "Benchmark failed due to verification mismatch or adapter error.\n");
        return 2;
    }
    return 0;
}
