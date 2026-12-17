#include "fastjson.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint8_t* read_entire_file(const char* path, size_t* out_len) {
    FILE* fp = fopen(path, "rb");
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    long sz = ftell(fp);
    if (sz < 0) {
        fclose(fp);
        return NULL;
    }
    rewind(fp);
    size_t len = (size_t)sz;
    uint8_t* buf = (uint8_t*)malloc(len > 0 ? len : 1);
    if (!buf) {
        fclose(fp);
        return NULL;
    }
    if (len > 0 && fread(buf, 1, len, fp) != len) {
        free(buf);
        fclose(fp);
        return NULL;
    }
    fclose(fp);
    *out_len = len;
    return buf;
}

static fj_status validate_skip(const char* buf, size_t len, fj_mode mode, bool padded) {
    fj_scanner s;
    if (padded) {
        fj_init_padded(&s, buf, len, mode, FJ_FLAG_MUTABLE);
    } else {
        fj_init(&s, buf, len, mode);
    }
    fj_status st = fj_skip_value(&s);
    if (st != FJ_OK) return st;
    return fj_finish_root(&s);
}

static fj_status validate_pull(char* buf, size_t len, fj_mode mode, bool padded, bool inplace) {
    fj_scanner s;
    if (padded) {
        fj_init_padded(&s, buf, len, mode, inplace ? FJ_FLAG_MUTABLE : 0);
    } else {
        fj_init(&s, buf, len, mode);
    }

    struct {
        uint8_t is_obj;
        union {
            fj_obj obj;
            fj_arr arr;
        } u;
    } stack[FJ_DEFAULT_MAX_DEPTH + 16];
    int sp = 0;

    size_t scratch_cap = len + 64;
    char* scratch = inplace ? NULL : (char*)malloc(scratch_cap);
    if (!inplace && !scratch) return FJ_ERR_BUFFER_TOO_SMALL;

    fj_status st = FJ_OK;
    for (;;) {
        fj_type t;
        st = fj_peek_type(&s, &t);
        if (st != FJ_OK) break;

        if (t == FJ_TYPE_OBJECT) {
            if (sp >= (int)(FJ_DEFAULT_MAX_DEPTH + 16)) {
                st = FJ_ERR_MAX_DEPTH;
                break;
            }
            stack[sp].is_obj = 1;
            st = fj_obj_begin(&s, &stack[sp].u.obj);
            if (st != FJ_OK) break;
            sp++;
        } else if (t == FJ_TYPE_ARRAY) {
            if (sp >= (int)(FJ_DEFAULT_MAX_DEPTH + 16)) {
                st = FJ_ERR_MAX_DEPTH;
                break;
            }
            stack[sp].is_obj = 0;
            st = fj_arr_begin(&s, &stack[sp].u.arr);
            if (st != FJ_OK) break;
            sp++;
        } else if (t == FJ_TYPE_STRING) {
            fj_str sv;
            if (inplace) {
                st = fj_get_str_inplace(&s, &sv);
            } else {
                st = fj_get_str_copy(&s, scratch, scratch_cap, &sv);
            }
            if (st != FJ_OK) break;
        } else if (t == FJ_TYPE_NUMBER) {
            fj_str raw_num;
            st = fj_get_raw_num(&s, &raw_num);
            if (st != FJ_OK) break;
        } else if (t == FJ_TYPE_BOOL) {
            bool b = false;
            st = fj_get_bool(&s, &b);
            if (st != FJ_OK) break;
        } else {
            st = fj_get_null(&s);
            if (st != FJ_OK) break;
        }

        while (sp > 0) {
            if (stack[sp - 1].is_obj) {
                fj_str k;
                st = fj_obj_next(&s, &stack[sp - 1].u.obj, &k);
                if (st == FJ_OK) break;
                if (st != FJ_END) goto done;
                sp--;
            } else {
                st = fj_arr_next(&s, &stack[sp - 1].u.arr);
                if (st == FJ_OK) break;
                if (st != FJ_END) goto done;
                sp--;
            }
        }
        if (sp == 0) {
            st = FJ_OK;
            break;
        }
    }

done:
    free(scratch);
    if (st != FJ_OK) return st;
    return fj_finish_root(&s);
}

static fj_status validate_read_val(const char* buf, size_t len, fj_mode mode, bool padded) {
    fj_scanner s;
    if (padded) {
        fj_init_padded(&s, buf, len, mode, 0);
    } else {
        fj_init(&s, buf, len, mode);
    }

    struct {
        uint8_t is_obj;
        union {
            fj_obj obj;
            fj_arr arr;
        } u;
    } stack[FJ_DEFAULT_MAX_DEPTH + 16];
    int sp = 0;

    fj_status st = FJ_OK;
    for (;;) {
        fj_val v;
        st = fj_read_val(&s, &v);
        if (st != FJ_OK) return st;

        if (v.type == FJ_TYPE_OBJECT) {
            if (sp >= (int)(FJ_DEFAULT_MAX_DEPTH + 16)) return FJ_ERR_MAX_DEPTH;
            stack[sp].is_obj = 1;
            st = fj_obj_begin(&s, &stack[sp].u.obj);
            if (st != FJ_OK) return st;
            sp++;
        } else if (v.type == FJ_TYPE_ARRAY) {
            if (sp >= (int)(FJ_DEFAULT_MAX_DEPTH + 16)) return FJ_ERR_MAX_DEPTH;
            stack[sp].is_obj = 0;
            st = fj_arr_begin(&s, &stack[sp].u.arr);
            if (st != FJ_OK) return st;
            sp++;
        }

        while (sp > 0) {
            if (stack[sp - 1].is_obj) {
                fj_str k;
                st = fj_obj_next(&s, &stack[sp - 1].u.obj, &k);
                if (st == FJ_OK) break;
                if (st != FJ_END) return st;
                sp--;
            } else {
                st = fj_arr_next(&s, &stack[sp - 1].u.arr);
                if (st == FJ_OK) break;
                if (st != FJ_END) return st;
                sp--;
            }
        }
        if (sp == 0) break;
    }

    return fj_finish_root(&s);
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <file1.json> [file2.json ...]\n", argv[0]);
        return 2;
    }

    int y_pass = 0, y_fail = 0;
    int n_pass = 0, n_fail = 0;
    int i_accept = 0, i_reject = 0;
    int mismatch_fail = 0;

    for (int i = 1; i < argc; i++) {
        const char* path = argv[i];
        const char* base = strrchr(path, '/');
        base = base ? base + 1 : path;

        size_t len = 0;
        uint8_t* exact = read_entire_file(path, &len);
        if (!exact) {
            fprintf(stderr, "ERROR: cannot read %s\n", path);
            return 2;
        }

        // Exact padded mutable copies for skip + in-place pull
        char* pbuf1 = (char*)calloc(len + FJ_PADDING, 1);
        char* pbuf2 = (char*)calloc(len + FJ_PADDING, 1);
        char* pbuf3 = (char*)calloc(len + FJ_PADDING, 1);
        if (!pbuf1 || !pbuf2 || !pbuf3) {
            fprintf(stderr, "ERROR: OOM\n");
            return 2;
        }
        if (len > 0) {
            memcpy(pbuf1, exact, len);
            memcpy(pbuf2, exact, len);
            memcpy(pbuf3, exact, len);
        }

        // Strict validation across all 4 paths (must all agree!)
        fj_status st_skip_pad   = validate_skip(pbuf1, len, FJ_MODE_STRICT, true);
        fj_status st_skip_unpad = validate_skip((const char*)exact, len, FJ_MODE_STRICT, false);
        fj_status st_pull_pad   = validate_pull(pbuf2, len, FJ_MODE_STRICT, true, true);
        fj_status st_pull_unpad = validate_pull((char*)exact, len, FJ_MODE_STRICT, false, false);

        // Also test fj_read_val + FJ_MODE_FAST safety (never crash/OOB under ASan/UBSan)
        fj_status st_rv_pad   = validate_read_val(pbuf3, len, FJ_MODE_STRICT, true);
        fj_status st_rv_unpad = validate_read_val((const char*)exact, len, FJ_MODE_STRICT, false);
        (void)validate_skip(pbuf1, len, FJ_MODE_FAST, true);
        (void)validate_skip((const char*)exact, len, FJ_MODE_FAST, false);
        (void)validate_pull((char*)exact, len, FJ_MODE_FAST, false, false);
        (void)validate_read_val(pbuf3, len, FJ_MODE_FAST, true);
        (void)validate_read_val((const char*)exact, len, FJ_MODE_FAST, false);

        int ok_sp = (st_skip_pad == FJ_OK);
        int ok_su = (st_skip_unpad == FJ_OK);
        int ok_pp = (st_pull_pad == FJ_OK);
        int ok_pu = (st_pull_unpad == FJ_OK);

        if (!(ok_sp == ok_su && ok_sp == ok_pp && ok_sp == ok_pu)) {
            fprintf(stderr,
                    "MISMATCH [%s]: skip_pad=%d skip_unpad=%d pull_pad=%d pull_unpad=%d\n",
                    base, st_skip_pad, st_skip_unpad, st_pull_pad, st_pull_unpad);
            mismatch_fail++;
        }

        // For fj_read_val: must agree with padded/unpadded and never accept invalid JSON
        if ((st_rv_pad == FJ_OK) != (st_rv_unpad == FJ_OK)) {
            fprintf(stderr, "MISMATCH_RV [%s]: rv_pad=%d rv_unpad=%d\n",
                    base, st_rv_pad, st_rv_unpad);
            mismatch_fail++;
        }
        if (base[0] == 'n' && (st_rv_pad == FJ_OK || st_rv_unpad == FJ_OK)) {
            fprintf(stderr, "FAIL_RV(n_) [%s]: fj_read_val accepted invalid JSON\n", base);
            mismatch_fail++;
        }
        // For y_*, fj_read_val must also accept (unless IEEE-754 double overflow)
        if (base[0] == 'y' && st_rv_pad != FJ_OK && st_rv_pad != FJ_ERR_NUMBER_OVERFLOW) {
            fprintf(stderr, "FAIL_RV(y_) [%s]: fj_read_val rejected valid JSON (st=%d)\n",
                    base, st_rv_pad);
            mismatch_fail++;
        }

        if (base[0] == 'y') {
            if (ok_sp && ok_su && ok_pp && ok_pu) {
                y_pass++;
            } else {
                fprintf(stderr, "FAIL(y_) [%s]: skip_pad=%d pull_pad=%d\n",
                        base, st_skip_pad, st_pull_pad);
                y_fail++;
            }
        } else if (base[0] == 'n') {
            if (!ok_sp && !ok_su && !ok_pp && !ok_pu) {
                n_pass++;
            } else {
                fprintf(stderr, "FAIL(n_) [%s]: accepted! skip_pad=%d pull_pad=%d\n",
                        base, st_skip_pad, st_pull_pad);
                n_fail++;
            }
        } else if (base[0] == 'i') {
            if (ok_sp) i_accept++;
            else i_reject++;
        }

        free(pbuf3);
        free(pbuf2);
        free(pbuf1);
        free(exact);
    }

    printf("JSONTestSuite summary:\n");
    printf("  y_ (must accept): %d passed, %d failed\n", y_pass, y_fail);
    printf("  n_ (must reject): %d passed, %d failed\n", n_pass, n_fail);
    printf("  i_ (impl-def):    %d accepted, %d rejected (0 crashes/UB)\n", i_accept, i_reject);
    printf("  consistency:      %d mismatches\n", mismatch_fail);

    return (y_fail == 0 && n_fail == 0 && mismatch_fail == 0) ? 0 : 1;
}
