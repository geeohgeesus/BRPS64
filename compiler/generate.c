#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include <fenv.h>
#include <stdio.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include "sha256.h"
#include "ps5host.h"

int brps64_lz4_block(const uint8_t *, size_t, uint8_t *, size_t);
extern const struct _frozen brps64_frozen_modules[];

int brp_python_isatty(int fd) { (void)fd; return 0; }

int __flt_rounds(void) {
    switch (fegetround()) {
    case FE_TONEAREST: return 1;
    case FE_TOWARDZERO: return 0;
    case FE_UPWARD: return 2;
    case FE_DOWNWARD: return 3;
    default: return -1;
    }
}

static PyObject *decompress(PyObject *self, PyObject *args) {
    const char *source;
    Py_ssize_t size, expected;
    (void)self;
    if (!PyArg_ParseTuple(args, "y#n", &source, &size, &expected)) return NULL;
    if (expected < 0 || expected > (512u << 20)) {
        PyErr_SetString(PyExc_ValueError, "Invalid uncompressed segment size");
        return NULL;
    }
    PyObject *result = PyBytes_FromStringAndSize(NULL, expected);
    if (!result) return NULL;
    if (brps64_lz4_block((const uint8_t *)source, (size_t)size,
                         (uint8_t *)PyBytes_AS_STRING(result), (size_t)expected)) {
        Py_DECREF(result);
        PyErr_SetString(PyExc_ValueError, "Invalid LZ4 segment");
        return NULL;
    }
    return result;
}

static PyObject *digest(PyObject *self, PyObject *arg) {
    unsigned char out[32];
    Py_buffer buffer;
    (void)self;
    if (PyObject_GetBuffer(arg, &buffer, PyBUF_SIMPLE) < 0) return NULL;
    pl_sha256(buffer.buf, (size_t)buffer.len, out);
    PyBuffer_Release(&buffer);
    return PyBytes_FromStringAndSize((const char *)out, sizeof out);
}

static PyObject *read_input_file(PyObject *arg, off_t minimum, off_t maximum) {
    const char *path = PyUnicode_AsUTF8(arg);
    if (!path) return NULL;
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return PyErr_SetFromErrnoWithFilename(PyExc_OSError, path);
    off_t length = lseek(fd, 0, SEEK_END);
    if (length < 0 || lseek(fd, 0, SEEK_SET) < 0) {
        const int saved = errno;
        close(fd);
        errno = saved;
        return PyErr_SetFromErrnoWithFilename(PyExc_OSError, path);
    }
    if (length < minimum || length > maximum) {
        close(fd);
        PyErr_Format(PyExc_ValueError, "Invalid input size for %s", path);
        return NULL;
    }
    PyObject *bytes = PyBytes_FromStringAndSize(NULL, (Py_ssize_t)length);
    if (bytes) {
        size_t pos = 0;
        while (pos < (size_t)length) {
            ssize_t n = read(fd, PyBytes_AS_STRING(bytes) + pos, (size_t)length - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) {
                if (!n) errno = EIO;
                PyErr_SetFromErrnoWithFilename(PyExc_OSError, path);
                Py_CLEAR(bytes);
                break;
            }
            pos += (size_t)n;
        }
    }
    close(fd);
    return bytes;
}

void barrel_checkpoint_module(const void *, size_t);
int barrel_reuse_unit(const char *);
static PyObject *reuse_unit(PyObject *self, PyObject *arg) {
    (void)self;
    const char *path = PyUnicode_AsUTF8(arg);
    if (!path) return NULL;
    int reused = barrel_reuse_unit(path);
    if (reused < 0) {
        PyErr_SetString(PyExc_RuntimeError, "CPU queue stopped during resume");
        return NULL;
    }
    return PyBool_FromLong(reused);
}

static PyObject *read_module(PyObject *self, PyObject *arg) {
    (void)self;
    PyObject *module = read_input_file(arg, 256, 512ll << 20);
    if (module) barrel_checkpoint_module(PyBytes_AS_STRING(module), (size_t)PyBytes_GET_SIZE(module));
    return module;
}

static PyObject *read_render_settings(PyObject *self, PyObject *arg) {
    (void)self;
    return read_input_file(arg, 1, 1 << 20);
}

int barrel_submit_source(const char *, const char *, size_t);
void barrel_begin_compile(const char *, const char *);
#include "../runtime/setup/direct_target.h"

static PyObject *direct_targets(PyObject *self, PyObject *args) {
    (void)self;
    Py_buffer image;
    Py_ssize_t begin, end, text_bytes;
    if (!PyArg_ParseTuple(args, "y*nnn", &image, &begin, &end, &text_bytes)) return NULL;
    if (begin < 0 || begin > end || end > text_bytes || text_bytes > image.len ||
        text_bytes > INT32_MAX || ((begin | end) & 3)) {
        PyBuffer_Release(&image);
        PyErr_SetString(PyExc_ValueError, "Invalid function range during CPU discovery");
        return NULL;
    }
    PyObject *targets = PyList_New(0);
    for (Py_ssize_t pc = begin; targets && pc < end; pc += 4) {
        uint32_t word, encoded;
        memcpy(&word, (const unsigned char *)image.buf + pc, sizeof word);
        if (!brps64_direct_target(word, (uint32_t)pc, (uint32_t)begin, (uint32_t)end,
                                  (uint32_t)text_bytes, &encoded)) continue;
        PyObject *value = PyLong_FromUnsignedLong(encoded);
        if (!value || PyList_Append(targets, value) < 0) Py_CLEAR(targets);
        Py_XDECREF(value);
    }
    PyBuffer_Release(&image);
    return targets;
}

int barrel_setup_cancelled(void);
static PyObject *write_unit(PyObject *self, PyObject *args) {
    (void)self;
    const char *path, *data;
    Py_ssize_t size;
    if (!PyArg_ParseTuple(args, "sy#", &path, &data, &size)) return NULL;
    int result = barrel_submit_source(path, data, (size_t)size);
    if (result != 0) {
        if (barrel_setup_cancelled()) PyErr_SetString(PyExc_InterruptedError, "Build cancelled");
        else PyErr_Format(PyExc_RuntimeError, "Native C++ compilation failed (%d)", result);
        return NULL;
    }
    Py_RETURN_NONE;
}

int barrel_setup_cpu_progress(const char *, unsigned long long, unsigned long long);
int barrel_compile_queued(const char *, const char *);
void barrel_reset_queue(void);

int barrel_object_progress(size_t);
static PyObject *progress(PyObject *self, PyObject *args) {
    (void)self;
    const char *stage;
    unsigned long long done, total;
    if (!PyArg_ParseTuple(args,"sKK",&stage,&done,&total)) return NULL;
    int keep = !strcmp(stage, "Building CPU objects") ? barrel_object_progress((size_t)total)
                                                      : barrel_setup_cpu_progress(stage,done,total);
    if (!keep) {
        PyErr_SetString(PyExc_InterruptedError,"Build cancelled");
        return NULL;
    }
    Py_RETURN_NONE;
}

#include <stdbool.h>
int brps64_lz4_with_dictionary(const uint8_t *, size_t, uint8_t *, size_t, const uint8_t *, size_t);
#include "Hacl_Hash_SHA1.h"
int barrel_shader_open(const char *,const char *,uint64_t *);
void barrel_shader_close(void);
int barrel_shader_read(uint64_t,void *,size_t);
bool barrel_have_shader(const char *);
int barrel_save_shader(const char *,const char *,const char *,const char *,size_t);

static PyObject *read_archive(PyObject *self, PyObject *args) {
    (void)self;
    unsigned long long at;
    Py_ssize_t n;
    if (!PyArg_ParseTuple(args,"Kn",&at,&n)) return NULL;
    if (n < 0 || n > (64 << 20)) { PyErr_SetString(PyExc_ValueError,"Invalid asset read size"); return NULL; }
    PyObject *bytes = PyBytes_FromStringAndSize(NULL,n);
    if (!bytes) return NULL;
    if (barrel_shader_read(at,PyBytes_AS_STRING(bytes),(size_t)n)!=0) {
        Py_DECREF(bytes);
        PyErr_SetString(PyExc_OSError,"Could not read the selected game archive");
        return NULL;
    }
    return bytes;
}
static PyObject *lz4_dict(PyObject *self, PyObject *args) {
    (void)self;
    const uint8_t *src,*dict;
    Py_ssize_t packed,expected,dict_len;
    if (!PyArg_ParseTuple(args,"y#ny#",&src,&packed,&expected,&dict,&dict_len)) return NULL;
    if (expected <= 0 || expected > 65536 || dict_len > 65536 || packed > 66048) {
        PyErr_SetString(PyExc_ValueError,"Invalid archive block lengths"); return NULL;
    }
    PyObject *bytes=PyBytes_FromStringAndSize(NULL,expected);
    if (!bytes) return NULL;
    if (brps64_lz4_with_dictionary(src,(size_t)packed,(uint8_t *)PyBytes_AS_STRING(bytes),
                                   (size_t)expected,dict,(size_t)dict_len)!=0) {
        Py_DECREF(bytes);
        PyErr_SetString(PyExc_ValueError,"Invalid LZ4 block"); return NULL;
    }
    return bytes;
}
static PyObject *sha1_id(PyObject *self, PyObject *arg) {
    (void)self;
    Py_buffer b;
    if (PyObject_GetBuffer(arg,&b,PyBUF_SIMPLE)<0) return NULL;
    if (b.len < 0 || b.len > (32 << 20)) {
        PyBuffer_Release(&b);PyErr_SetString(PyExc_ValueError,"Invalid shader length");return NULL;
    }
    uint8_t hash[20];char id[17];
    Hacl_Hash_SHA1_hash(hash,(uint8_t *)b.buf,(uint32_t)b.len);
    PyBuffer_Release(&b);
    for (size_t i=0;i<8;++i) snprintf(id+i*2,3,"%02x",(unsigned)hash[i]);
    return PyUnicode_FromStringAndSize(id,16);
}
static PyObject *have_shader(PyObject *self, PyObject *arg) {
    (void)self;
    const char *key=PyUnicode_AsUTF8(arg);
    if (!key) return NULL;
    return PyBool_FromLong(barrel_have_shader(key));
}
static PyObject *unsupported_shader(PyObject *self, PyObject *args) {
    (void)self;
    const char *key, *stage, *reason;
    if (!PyArg_ParseTuple(args, "sss", &key, &stage, &reason)) return NULL;
    host_log_sync("shader", "Unsupported %.16s (%s): %.128s", key, stage,
                  reason[0] ? reason : "translator did not supply a reason");
    Py_RETURN_NONE;
}

static PyObject *save_shader(PyObject *self, PyObject *args) {
    (void)self;
    const char *key,*stage,*source,*metadata;
    Py_ssize_t length;
    if (!PyArg_ParseTuple(args,"ssss#",&key,&stage,&source,&metadata,&length)) return NULL;
    return PyBool_FromLong(barrel_save_shader(key,stage,source,metadata,(size_t)length)==0);
}

int barrel_save_render_settings(const void *, size_t);
static PyObject *save_render_settings(PyObject *self, PyObject *arg) {
    (void)self;
    if (!PyBytes_Check(arg)) {
        PyErr_SetString(PyExc_TypeError, "Expected encoded PS5 render settings");
        return NULL;
    }
    if (barrel_save_render_settings(PyBytes_AS_STRING(arg), (size_t)PyBytes_GET_SIZE(arg)) != 0) {
        PyErr_SetString(PyExc_OSError, "Could not save PS5 render settings");
        return NULL;
    }
    Py_RETURN_NONE;
}

int barrel_save_overlay(const void *,size_t);
static PyObject *save_overlay(PyObject *self,PyObject *arg) {
    (void)self;Py_buffer b;
    if (PyObject_GetBuffer(arg,&b,PyBUF_SIMPLE)<0) return NULL;
    int rc=barrel_save_overlay(b.buf,(size_t)b.len);PyBuffer_Release(&b);
    if (rc!=0) {PyErr_SetString(PyExc_OSError,"Could not save the native debug menu");return NULL;}
    Py_RETURN_NONE;
}
static PyObject *crc32_bytes(PyObject *self,PyObject *arg) {
    (void)self;Py_buffer b;
    if (PyObject_GetBuffer(arg,&b,PyBUF_SIMPLE)<0) return NULL;
    const unsigned char *data=(const unsigned char *)b.buf;uint32_t h=0xffffffffu;
    for (Py_ssize_t i=0;i<b.len;++i) {
        h ^= data[i];
        for (int j=0;j<8;++j) h=(h>>1)^((uint32_t)-(int32_t)(h&1u)&0xedb88320u);
    }
    PyBuffer_Release(&b);return PyLong_FromUnsignedLong(h^0xffffffffu);
}
static PyObject *sha1_bytes(PyObject *self,PyObject *arg) {
    (void)self;Py_buffer b;
    if (PyObject_GetBuffer(arg,&b,PyBUF_SIMPLE)<0) return NULL;
    if (b.len<0 || b.len>(32<<20)) {PyBuffer_Release(&b);PyErr_SetString(PyExc_ValueError,"Invalid identifier length");return NULL;}
    uint8_t hash[20];Hacl_Hash_SHA1_hash(hash,(uint8_t *)b.buf,(uint32_t)b.len);
    PyBuffer_Release(&b);return PyBytes_FromStringAndSize((const char *)hash,sizeof hash);
}

static PyMethodDef methods[] = {
    {"direct_targets", direct_targets, METH_VARARGS, NULL},
    {"save_render_settings",save_render_settings,METH_O,NULL},
    {"save_overlay",save_overlay,METH_O,NULL},{"crc32",crc32_bytes,METH_O,NULL},{"sha1_bytes",sha1_bytes,METH_O,NULL},
    {"read_archive",read_archive,METH_VARARGS,NULL}, {"lz4_dict",lz4_dict,METH_VARARGS,NULL},
    {"sha1_id",sha1_id,METH_O,NULL}, {"have_shader",have_shader,METH_O,NULL},
    {"unsupported_shader",unsupported_shader,METH_VARARGS,NULL},
    {"save_shader",save_shader,METH_VARARGS,NULL},
    {"progress",progress,METH_VARARGS,NULL},
    {"read_render_settings",read_render_settings,METH_O,NULL},
    {"reuse_unit",reuse_unit,METH_O,NULL},
    {"read_module",read_module,METH_O,NULL}, {"write_unit",write_unit,METH_VARARGS,NULL},
    {"lz4", decompress, METH_VARARGS, NULL}, {"sha256", digest, METH_O, NULL}, {NULL, NULL, 0, NULL}
};
static PyModuleDef tools_module = {
    PyModuleDef_HEAD_INIT, .m_name = "_brtools", .m_size = -1, .m_methods = methods
};

static PyObject *create_tools(void) { return PyModule_Create(&tools_module); }

static int brps64_start_python(void) {
    static int registered;
    if (!registered) {
        if (PyImport_AppendInittab("_brtools", create_tools) < 0) return -1;
        registered = 1;
    }
    PyImport_FrozenModules = brps64_frozen_modules;
    PyConfig config;
    PyConfig_InitIsolatedConfig(&config);
    config.install_signal_handlers = 0;
    config.write_bytecode = 0;
    config.site_import = 0;
    config.user_site_directory = 0;
    config.parse_argv = 0;
    config.configure_c_stdio = 0;
    config.use_hash_seed = 1;
    config.hash_seed = 1;
    config.module_search_paths_set = 1;
    PyStatus status = PyConfig_SetString(&config, &config.program_name, L"/app0/eboot.bin");
    if (!PyStatus_Exception(status)) status = PyConfig_SetString(&config, &config.executable, L"/app0/eboot.bin");
    if (!PyStatus_Exception(status)) status = PyConfig_SetString(&config, &config.base_executable, L"/app0/eboot.bin");
    wchar_t **roots[] = {&config.home, &config.prefix, &config.base_prefix, &config.exec_prefix,
                         &config.base_exec_prefix, &config.stdlib_dir};
    for (unsigned i = 0; i < sizeof roots / sizeof roots[0] && !PyStatus_Exception(status); ++i)
        status = PyConfig_SetString(&config, roots[i], L"/app0");
    if (!PyStatus_Exception(status))
        status = PyWideStringList_Append(&config.argv, L"/app0/eboot.bin");
    if (!PyStatus_Exception(status)) status = Py_InitializeFromConfig(&config);
    if (PyStatus_Exception(status))
        host_log_sync("setup", "CPU translator init failed: %s", status.err_msg ? status.err_msg : "unknown");
    PyConfig_Clear(&config);
    if (PyStatus_Exception(status)) return -2;

    return 0;
}

static void brps64_log_exception(void) {
        PyObject *exception = PyErr_GetRaisedException();
        PyObject *where = exception ? PyObject_Str(exception) : NULL;
        const char *msg = where ? PyUnicode_AsUTF8(where) : NULL;
        host_log_sync("setup", "Translation stopped: %s: %s", exception ? Py_TYPE(exception)->tp_name : "error",
                      msg ? msg : "unknown");
        PyObject *trace = exception ? PyException_GetTraceback(exception) : NULL;
        if (trace && PyTraceBack_Check(trace)) {
            for (PyTracebackObject *tb = (PyTracebackObject *)trace; tb; tb = tb->tb_next) {
                PyCodeObject *code = PyFrame_GetCode(tb->tb_frame);
                if (!code) continue;
                const char *scope = PyUnicode_AsUTF8(code->co_name);
                host_log_sync("setup","Translator frame %s line %d", scope ? scope : "?", PyFrame_GetLineNumber(tb->tb_frame));
                Py_DECREF(code);
            }
        }
        Py_XDECREF(trace);
        Py_XDECREF(where);
        Py_XDECREF(exception);
}

int brps64_generate_module(const char *input, const char *name, const char *out) {
    host_log_sync("setup", "Starting embedded CPU translator for %s", name);
    barrel_reset_queue();
    int started = brps64_start_python();
    if (started != 0) return started;
    barrel_begin_compile(name, out);
    host_log_sync("setup", "Embedded CPU translator initialized");
    PyObject *module = PyImport_ImportModule("brps64_lift");
    PyObject *result = module ? PyObject_CallMethod(module, "lift", "sss", input, name, out) : NULL;
    int count = -1, batches = 0;
    if (result && PyArg_ParseTuple(result, "ii", &count, &batches)) {
        host_log_sync("setup", "Generated %s: %d functions, %d translation files", name, count, batches);

    }
    else if (PyErr_Occurred()) {
        brps64_log_exception();
    }
    Py_XDECREF(result);
    Py_XDECREF(module);
    if (Py_FinalizeEx() < 0) { barrel_reset_queue(); return -3; }
    if (count > 0 && barrel_compile_queued(out,name) != 0) {
        host_log_sync("setup","Native compilation or linking stopped for %s",name);
        count = -4;
    }
    barrel_reset_queue();
    return count;
}

int brps64_rebuild_menu(const char *game, const char *cache) {
    uint64_t size;
    if (barrel_shader_open(game, cache, &size) < 0) return -1;
    int status = brps64_start_python();
    if (status == 0) {
        PyObject *module = PyImport_ImportModule("brps64_shader");
        PyObject *result = module ? PyObject_CallMethod(module, "build_menu", "K", (unsigned long long)size) : NULL;
        status = result ? 0 : -1;
        if (PyErr_Occurred()) brps64_log_exception();
        Py_XDECREF(result);
        Py_XDECREF(module);
        if (Py_FinalizeEx() < 0) status = -1;
    }
    barrel_shader_close();
    return status;
}

int brps64_build_shaders(const char *game,const char *output) {
    uint64_t size=0;
    if (barrel_shader_open(game,output,&size)<0) return -1;
    if (brps64_start_python()!=0) { barrel_shader_close(); return -2; }
    host_log_sync("setup","Scanning verified asset archive for GPU programs (%llu bytes)",(unsigned long long)size);
    PyObject *module=PyImport_ImportModule("brps64_shader");
    PyObject *r=module ? PyObject_CallMethod(module,"build","Ks",(unsigned long long)size,game) : NULL;
    int good=0,unsupported=0,errors=0,packages=0,status=-3;
    if (r && PyArg_ParseTuple(r,"iiii",&good,&unsupported,&errors,&packages)) {
        host_log_sync("setup","Shaders: %d usable, %d unsupported, %d failed; %d archive packages",
                      good,unsupported,errors,packages);
        if (good>0 && errors==0) status=good;
    } else if (PyErr_Occurred()) brps64_log_exception();
    Py_XDECREF(r);Py_XDECREF(module);
    if (Py_FinalizeEx()<0) status=-4;
    barrel_shader_close();
    return status;
}

/* The runtime and the installer use this interpreter in separate phases. Only
   the shader worker initializes, calls and finalizes Python during gameplay. */
int brps64_translate_stage(const char *key, const void *ctl, size_t nctl,
                           const void *code, size_t ncode, const void *cb, size_t ncb) {
    if (brps64_start_python() != 0) return -1;
    PyObject *mod = PyImport_ImportModule("brps64_shader");
    PyObject *result = mod ? PyObject_CallMethod(mod, "compile_runtime", "sy#y#y#",
        key, (const char *)ctl, (Py_ssize_t)nctl, (const char *)code, (Py_ssize_t)ncode,
        ncb ? (const char *)cb : "", (Py_ssize_t)ncb) : NULL;
    int status = result ? (int)PyLong_AsLong(result) : -1;
    if (PyErr_Occurred()) { brps64_log_exception(); status = -1; }
    Py_XDECREF(result);
    Py_XDECREF(mod);
    if (Py_FinalizeEx() < 0) status = -1;
    return status;
}
