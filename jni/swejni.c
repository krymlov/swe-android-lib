/*
 * Author    Yura Krymlov
 * Created   2021-02
 * Version   2.10.04
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#endif

#include "swephexp.h"
#include "swejni.h"

/*
 * Arrays (2026-12-03). Every double[] goes through a stack buffer: Get<Type>ArrayRegion() in,
 * Set<Type>ArrayRegion() out. Nothing is pinned or malloc()ed by the VM, input arrays are never
 * copied back, and Swiss Ephemeris writes only into a buffer of the size its documentation asks
 * to declare (BUF), never into the Java heap. Before the C call each argument is checked:
 *      null            NullPointerException (C would dereference it and take the VM down),
 *                      unless the C function accepts NULL there (OPT),
 *      length < MIN    ArrayIndexOutOfBoundsException (MIN = the values C fills or reads),
 * and the wrapper returns at once - the C function is not called. min(length, BUF) values are
 * copied in and, for out-parameters, back, so values beyond what C writes keep the caller's
 * contents and a longer array is never written past BUF. The pure-Java port throws the same
 * exceptions for null and for a too short array.
 *
 * Strings (2026-12-03). GetStringUTFChars() and NewStringUTF() speak modified UTF-8, which C
 * does not: a Cyrillic ephemeris path did not open on Windows (fopen() takes the ANSI code page),
 * and a serr with such a path in it was not valid modified UTF-8 (CheckJNI on Android aborts the
 * process). Text goes to C as UTF-8 - what the data files and the sources of Swiss Ephemeris
 * hold - and a path (swe_set_ephe_path, swe_set_jpl_file) in the ANSI code page on Windows;
 * from C valid UTF-8 comes back as UTF-8, anything else as the ANSI code page (Windows) or
 * Latin-1. See jstrToNative() and newJString().
 *
 * Exceptions (2026-12-03). JNI calls other than the exception and Release ones are not allowed
 * while an exception is pending; every helper below checks ExceptionCheck() first and does
 * nothing then, and the wrappers return before the C call.
 */

#define JSTR_BUF 2048  /* longest string passed to C, bytes with the terminating '\0' */

/* java.lang.StringBuilder and the exception classes: global references and method IDs,
 * taken in JNI_OnLoad (or on first use). The classes are loaded by the bootstrap loader,
 * so the IDs stay valid for the life of the VM; a race only stores the same values. */
static jclass sbClass_ = NULL, npeClass_ = NULL, aioobeClass_ = NULL;
static jmethodID sbLength_ = NULL, sbToString_ = NULL, sbSetLength_ = NULL, sbAppend_ = NULL;

static jclass globalClass(JNIEnv *env, const char *name) {
    jclass local = (*env)->FindClass(env, name);
    if (NULL == local) return NULL;
    jclass global = (jclass) (*env)->NewGlobalRef(env, local);
    (*env)->DeleteLocalRef(env, local);
    return global;
}

static int initCache(JNIEnv *env) {
    if (NULL != sbAppend_) return 1;
    if (NULL == sbClass_) sbClass_ = globalClass(env, "java/lang/StringBuilder");
    if (NULL == npeClass_) npeClass_ = globalClass(env, "java/lang/NullPointerException");
    if (NULL == aioobeClass_) aioobeClass_ = globalClass(env, "java/lang/ArrayIndexOutOfBoundsException");
    if (NULL == sbClass_ || NULL == npeClass_ || NULL == aioobeClass_) return 0;
    sbLength_ = (*env)->GetMethodID(env, sbClass_, "length", "()I");
    sbToString_ = (*env)->GetMethodID(env, sbClass_, "toString", "()Ljava/lang/String;");
    sbSetLength_ = (*env)->GetMethodID(env, sbClass_, "setLength", "(I)V");
    jmethodID append = (*env)->GetMethodID(env, sbClass_, "append", "(Ljava/lang/String;)Ljava/lang/StringBuilder;");
    if (NULL == sbLength_ || NULL == sbToString_ || NULL == sbSetLength_ || NULL == append) return 0;
    sbAppend_ = append;
    return 1;
}

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *reserved) {
    JNIEnv *env = NULL;
    (void) reserved;
    if ((*vm)->GetEnv(vm, (void **) &env, JNI_VERSION_1_6) != JNI_OK) return JNI_ERR;
    if (!initCache(env)) return JNI_ERR;
    return JNI_VERSION_1_6;
}

static void throwNew(JNIEnv *env, jclass clazz, const char *msg) {
    if (!(*env)->ExceptionCheck(env) && NULL != clazz) (*env)->ThrowNew(env, clazz, msg);
}

/* ---- strings ---------------------------------------------------------------------------- */

/* UTF-16 -> UTF-8 into buf (always terminated, whole characters only, at most size - 1 bytes) */
static void utf16ToUtf8(const jchar *w, jsize n, char *buf, size_t size) {
    size_t o = 0;
    for (jsize i = 0; i < n; i++) {
        unsigned long c = w[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < n && w[i + 1] >= 0xDC00 && w[i + 1] <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (w[i + 1] - 0xDC00);
            i++;
        }
        char t[4];
        size_t k;
        if (c < 0x80) { t[0] = (char) c; k = 1; }
        else if (c < 0x800) { t[0] = (char) (0xC0 | (c >> 6)); t[1] = (char) (0x80 | (c & 0x3F)); k = 2; }
        else if (c < 0x10000) { t[0] = (char) (0xE0 | (c >> 12)); t[1] = (char) (0x80 | ((c >> 6) & 0x3F));
                                t[2] = (char) (0x80 | (c & 0x3F)); k = 3; }
        else { t[0] = (char) (0xF0 | (c >> 18)); t[1] = (char) (0x80 | ((c >> 12) & 0x3F));
               t[2] = (char) (0x80 | ((c >> 6) & 0x3F)); t[3] = (char) (0x80 | (c & 0x3F)); k = 4; }
        if (o + k > size - 1) break;
        memcpy(buf + o, t, k);
        o += k;
    }
    buf[o] = '\0';
}

/*
 * Java string -> C string into buf (always terminated, truncated to size - 1 bytes); NULL for a
 * null string or when an exception is pending. UTF-8, as the text Swiss Ephemeris compares it
 * with (sefstars.txt, seorbel.txt, its own sources) is; a file system path (path != 0) goes in
 * the ANSI code page on Windows instead, because fopen() takes that.
 */
static const char *jstrToNative(JNIEnv *env, jstring s, char *buf, size_t size, int path) {
    if (NULL == s || (*env)->ExceptionCheck(env)) return NULL;
    *buf = '\0';
    jsize n = (*env)->GetStringLength(env, s);
    if (n > (jsize) size) n = (jsize) size;  /* one UTF-16 unit gives at least one byte */
    jchar wsmall[256];
    jchar *w = n <= 256 ? wsmall : (jchar *) malloc((size_t) n * sizeof(jchar));
    if (NULL == w) return buf;
    (*env)->GetStringRegion(env, s, 0, n, w);
#ifdef _WIN32
    if (path) {
        int len = WideCharToMultiByte(CP_ACP, 0, (LPCWCH) w, n, buf, (int) size - 1, NULL, NULL);
        buf[len > 0 ? len : 0] = '\0';
    } else
#endif
    utf16ToUtf8(w, n, buf, size);
    (void) path;
    if (w != wsmall) free(w);
    return buf;
}

/* UTF-8 -> UTF-16; an invalid sequence gives -1, or with lenient != 0 its first byte as Latin-1 */
static jsize utf8ToUtf16(const char *s, size_t n, jchar *w, int lenient) {
    const unsigned char *p = (const unsigned char *) s, *e = p + n;
    jsize len = 0;
    while (p < e) {
        unsigned long c = *p;
        int k = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : -1;
        int ok = k >= 0 && p + k < e;
        for (int j = 1; ok && j <= k; j++) ok = (p[j] & 0xC0) == 0x80;
        if (ok && k > 0) {
            c &= (unsigned long) (0x3F >> k);
            for (int j = 1; j <= k; j++) c = (c << 6) | (p[j] & 0x3F);
            ok = (k == 1 && c >= 0x80) || (k == 2 && c >= 0x800 && (c < 0xD800 || c > 0xDFFF))
                 || (k == 3 && c >= 0x10000 && c <= 0x10FFFF);
        }
        if (!ok) {
            if (!lenient) return -1;
            w[len++] = (jchar) *p++;
            continue;
        }
        p += k + 1;
        if (c >= 0x10000) {  /* 4 bytes -> surrogate pair: room enough */
            c -= 0x10000;
            w[len++] = (jchar) (0xD800 + (c >> 10));
            w[len++] = (jchar) (0xDC00 + (c & 0x3FF));
        } else {
            w[len++] = (jchar) c;
        }
    }
    return len;
}

/*
 * C string -> Java string; NULL for NULL or a pending exception. Valid UTF-8 is taken as UTF-8
 * (names from the data files, the degree sign, "Vondrak" with its accent); anything else is a
 * path or a message with a path in it: the ANSI code page on Windows, Latin-1 byte by byte
 * elsewhere. NewStringUTF() would read invalid modified UTF-8 there (CheckJNI aborts).
 */
static jstring newJString(JNIEnv *env, const char *s) {
    if (NULL == s || (*env)->ExceptionCheck(env)) return NULL;
    size_t n = strlen(s);
    jchar wsmall[256];
    jchar *w = n <= 256 ? wsmall : (jchar *) malloc(n * sizeof(jchar));
    if (NULL == w) return NULL;
    jsize len = utf8ToUtf16(s, n, w, 0);
    if (len < 0) {
#ifdef _WIN32
        len = n > 0 ? MultiByteToWideChar(CP_ACP, 0, s, (int) n, (LPWSTR) w, (int) n) : 0;
#else
        len = utf8ToUtf16(s, n, w, 1);
#endif
    }
    jstring r = (*env)->NewString(env, w, len);
    if (w != wsmall) free(w);
    return r;
}

/* ---- StringBuilder ---------------------------------------------------------------------- */

jstring getBuilderString(JNIEnv *env, jobject builder) {
    if (NULL == builder || (*env)->ExceptionCheck(env) || !initCache(env)) return NULL;
    jstring s = (jstring) (*env)->CallObjectMethod(env, builder, sbToString_);
    return (*env)->ExceptionCheck(env) ? NULL : s;
}

void emptyBuilder(JNIEnv *env, jobject builder) {
    if (NULL == builder || (*env)->ExceptionCheck(env) || !initCache(env)) return;
    (*env)->CallVoidMethod(env, builder, sbSetLength_, 0);
}

void appendToBuilder(JNIEnv *env, const char *chArray, jobject builder) {
    if (NULL == builder || NULL == chArray || (*env)->ExceptionCheck(env) || !initCache(env)) return;
    jstring s = newJString(env, chArray);
    if (NULL == s) return;
    jobject r = (*env)->CallObjectMethod(env, builder, sbAppend_, s);
    if (NULL != r) (*env)->DeleteLocalRef(env, r);
    (*env)->DeleteLocalRef(env, s);
}

/*
 * The builder's contents into buf (at most size - 1 bytes, always terminated), "" for an
 * empty or NULL builder: the caller's serr as the C function would see it - see
 * DEFINE_CHAR_SERR.
 */
void builderToChars(JNIEnv *env, jobject builder, char *buf, size_t size) {
    *buf = '\0';
    if (NULL == builder || (*env)->ExceptionCheck(env) || !initCache(env)) return;
    jint n = (*env)->CallIntMethod(env, builder, sbLength_);
    if ((*env)->ExceptionCheck(env) || 0 == n) return;
    jstring s = (jstring) (*env)->CallObjectMethod(env, builder, sbToString_);
    if (NULL == s) return;
    jstrToNative(env, s, buf, size, 0);
    (*env)->DeleteLocalRef(env, s);
}

/*
 * serr goes to Java whenever Swiss Ephemeris wrote something into it, whatever retc says:
 * swe_calc() and everything built on it report a fallback to Moshier ("... using Moshier eph.")
 * as a warning with a non-negative retc, exactly as the C API and the pure-Java port do. Until
 * 2026-11-23 most wrappers appended serr only when retc <= ERR, so through the native engine
 * that warning never reached the caller.
 *
 * The StringBuilder is the caller's char *serr, with the C semantics of an output buffer
 * (2026-12-02): the C function starts from what the builder holds, and the builder ends up
 * holding what the C buffer holds afterwards. So swe_calc() and the others that begin with
 * "*serr = '\0'" clear a warning left by an earlier call, a function that never touches serr
 * leaves it as it was, and one that strcat()s appends to it - as with the C API and the
 * pure-Java port. Until then serr started empty and was only appended to the builder, so a
 * builder reused across calls kept stale warnings (swetest -jplhor printed the warning of the
 * SE_ECL_NUT call of its header, swetest64 does not). The builder is rewritten only when the
 * C buffer changed, so a call that leaves serr alone costs one length() call.
 */
#define DEFINE_CHAR_SERR char serr[AS_MAXCH], serr_in_[AS_MAXCH]; \
    builderToChars(env, errBuilder, serr, AS_MAXCH); strcpy(serr_in_, serr);
#define ERR_BUILDER_APPEND_IF_SERR \
    if (NULL != errBuilder && 0 != strcmp(serr, serr_in_)) {   \
        emptyBuilder(env, errBuilder);                           \
        if (*serr != '\0') appendToBuilder(env, serr, errBuilder); \
    }

/* ---- arrays ----------------------------------------------------------------------------- */

/*
 * Checks a double[] argument and copies min(length, bufSize) values into buf (see the comment at
 * the top). *n gets the number of values copied, 0 for an allowed null. Returns 0 when an
 * exception is pending: the wrapper must return without calling C.
 */
static int dblArgIn(JNIEnv *env, jdoubleArray a, double *buf, jsize minLen, jsize bufSize,
                    int optional, const char *what, jsize *n) {
    *n = 0;
    if ((*env)->ExceptionCheck(env)) return 0;
    if (NULL == a) {
        if (optional) return 1;
        char msg[96];
        snprintf(msg, sizeof msg, "%s is null", what);
        throwNew(env, npeClass_, msg);
        return 0;
    }
    jsize len = (*env)->GetArrayLength(env, a);
    if (len < minLen) {
        char msg[96];
        snprintf(msg, sizeof msg, "%s: length %d < %d", what, (int) len, (int) minLen);
        throwNew(env, aioobeClass_, msg);
        return 0;
    }
    *n = len < bufSize ? len : bufSize;
    (*env)->GetDoubleArrayRegion(env, a, 0, *n, buf);
    return !(*env)->ExceptionCheck(env);
}

/* double[] argument NAME (Java array JARR) through a stack buffer; RET is the wrapper's return
 * value when the check fails (empty for void). NAME is NULL for an allowed null. */
#define DBL_ARG(JARR, NAME, MIN, BUF, OPT, RET)                                         \
    double NAME##_b_[BUF] = {0};                                                         \
    jsize NAME##_n_ = 0;                                                                 \
    if (!initCache(env) || !dblArgIn(env, JARR, NAME##_b_, (jsize) (MIN), (jsize) (BUF), \
                                     OPT, #NAME, &NAME##_n_)) return RET;              \
    double *NAME = (NULL != (JARR)) ? NAME##_b_ : NULL;

/* out-parameter back to Java: the values copied in by DBL_ARG */
#define DBL_PUT(JARR, NAME) \
    if (NULL != NAME && NAME##_n_ > 0 && !(*env)->ExceptionCheck(env)) \
        (*env)->SetDoubleArrayRegion(env, JARR, 0, NAME##_n_, NAME);

/* Length-aware writeback of COUNT values for the out-parameters that C fills through scalar
 * pointers: a null array is skipped, a shorter one gets what fits. */
static void putInts(JNIEnv *env, jintArray a, const int32 *src, jsize count) {
    if (NULL == a || (*env)->ExceptionCheck(env)) return;
    jint tmp[8];
    jsize n = (*env)->GetArrayLength(env, a);
    if (n > count) n = count;
    if (n > 8) n = 8;
    for (jsize i = 0; i < n; i++) tmp[i] = (jint) src[i];
    if (n > 0) (*env)->SetIntArrayRegion(env, a, 0, n, tmp);
}

static void putDoubles(JNIEnv *env, jdoubleArray a, const double *src, jsize count) {
    if (NULL == a || (*env)->ExceptionCheck(env)) return;
    jsize n = (*env)->GetArrayLength(env, a);
    if (n > count) n = count;
    if (n > 0) (*env)->SetDoubleArrayRegion(env, a, 0, n, src);
}

#define PUT_INT_ARRAY(JINT_ARRAY, SOURCE, COUNT) putInts(env, JINT_ARRAY, (const int32 *) (SOURCE), (jsize) (COUNT));
#define PUT_DBL_ARRAY(JDBL_ARRAY, SOURCE, COUNT) putDoubles(env, JDBL_ARRAY, (const double *) (SOURCE), (jsize) (COUNT));

/* Java string JSTRING as a C string CCSTRING (NULL for null), converted by jstrToNative():
 * UTF-8, or for a file system path the ANSI code page on Windows. */
#define GET_STRING_UTF_CHARS(IS_COPY, JSTRING, CCSTRING) \
    char CCSTRING##_b_[JSTR_BUF];                        \
    const char *CCSTRING = jstrToNative(env, JSTRING, CCSTRING##_b_, JSTR_BUF, 0);

#define GET_STRING_PATH_CHARS(IS_COPY, JSTRING, CCSTRING) \
    char CCSTRING##_b_[JSTR_BUF];                         \
    const char *CCSTRING = jstrToNative(env, JSTRING, CCSTRING##_b_, JSTR_BUF, 1);

#define RLZ_STRING_UTF_CHARS(IS_COPY, JSTRING, CCSTRING) (void) CCSTRING;

/* Bounded copy: swisseph writes the resolved name back into CHARS, so the
 * buffer must stay AS_MAXCH bytes long, but the incoming Java string may be
 * of any length - strcpy() would smash the stack. */
#define CPY_CSTRING_TO_CHARS(CCSTRING, CHARS)                    \
    char CHARS[AS_MAXCH];                                        \
    if (NULL == CCSTRING) *CHARS = '\0';                         \
    else {                                                       \
        strncpy(CHARS, CCSTRING, AS_MAXCH - 1);                  \
        CHARS[AS_MAXCH - 1] = '\0';                              \
    }

/* Same as CPY_CSTRING_TO_CHARS but with a caller-chosen buffer size, for the
 * rare out-parameter that does not fit in AS_MAXCH - swe_get_astro_models()
 * writes several hundred bytes even in its default case, and swetest.c (the
 * only upstream caller) sizes its own buffer at 2000 bytes, not AS_MAXCH. */
#define CPY_CSTRING_TO_CHARS_SIZED(CCSTRING, CHARS, SIZE)        \
    char CHARS[SIZE];                                            \
    if (NULL == CCSTRING) *CHARS = '\0';                         \
    else {                                                       \
        strncpy(CHARS, CCSTRING, (SIZE) - 1);                    \
        CHARS[(SIZE) - 1] = '\0';                                \
    }

#define BUILDER_APPEND_IF_DIFF(BUILDER, CCSTRING, CHARS)    \
    if (NULL != BUILDER && NULL != CCSTRING && 0 != strcmp(CCSTRING, CHARS)) { \
        emptyBuilder(env, BUILDER);                         \
        appendToBuilder(env, CHARS, BUILDER);               \
    }

/*
 * int32 swe_heliacal_ut(double tjdstart_ut, double *geopos, double *datm, double *dobs,
 * char *ObjectName, int32 TypeEvent, int32 iflag, double *dret, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_heliacal_ut
 * Signature: (D[D[D[DLjava/lang/String;II[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1heliacal_1ut(JNIEnv *env, jclass swephexp,
                                         jdouble tjdstart_ut, jdoubleArray geoposArray, jdoubleArray datmArray,
                                         jdoubleArray dobsArray, jstring objectName, jint typeEvent, jint iflag,
                                         jdoubleArray dretArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(geoposArray, geopos, 3, 3, 0, ERR)
    DBL_ARG(datmArray, datm, 4, 8, 0, ERR)
    DBL_ARG(dobsArray, dobs, 6, 8, 0, ERR)
    DBL_ARG(dretArray, dret, 3, 50, 0, ERR)

    GET_STRING_UTF_CHARS(isCopy, objectName, objName)
    CPY_CSTRING_TO_CHARS(objName, objectNameIn)

    int32 retc = swe_heliacal_ut(tjdstart_ut, geopos, datm, dobs, objectNameIn,
                                 typeEvent, iflag, dret, serr);
    DBL_PUT(datmArray, datm)
    DBL_PUT(dobsArray, dobs)
    DBL_PUT(dretArray, dret)
    RLZ_STRING_UTF_CHARS(isCopy, objectName, objName)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * int32 swe_heliacal_pheno_ut(double tjd_ut, double *geopos, double *datm, double *dobs,
 *  char *ObjectName, int32 TypeEvent, int32 helflag, double *darr, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_heliacal_pheno_ut
 * Signature: (D[D[D[DLjava/lang/String;II[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1heliacal_1pheno_1ut(JNIEnv *env, jclass swephexp,
                                                jdouble tjd_ut, jdoubleArray geoposArray,
                                                jdoubleArray datmArray, jdoubleArray dobsArray,
                                                jstring objectName, jint typeEvent, jint helflag,
                                                jdoubleArray darrArray, jobject errBuilder) {
    DEFINE_CHAR_SERR

    DBL_ARG(geoposArray, geopos, 3, 3, 0, ERR)
    DBL_ARG(datmArray, datm, 4, 8, 0, ERR)
    DBL_ARG(dobsArray, dobs, 6, 8, 0, ERR)
    DBL_ARG(darrArray, darr, 30, 50, 0, ERR)

    GET_STRING_UTF_CHARS(isCopy, objectName, objName)
    CPY_CSTRING_TO_CHARS(objName, objectNameIn)

    int32 retc = swe_heliacal_pheno_ut(tjd_ut, geopos, datm, dobs, objectNameIn, typeEvent, helflag, darr, serr);
    DBL_PUT(datmArray, datm)
    DBL_PUT(dobsArray, dobs)
    DBL_PUT(darrArray, darr)
    RLZ_STRING_UTF_CHARS(isCopy, objectName, objName)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * int32 swe_vis_limit_mag(double tjdut, double *geopos, double *datm, double *dobs,
 *      char *ObjectName, int32 helflag, double *dret, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_vis_limit_mag
 * Signature: (D[D[D[DLjava/lang/StringBuilder;I[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1vis_1limit_1mag(JNIEnv *env, jclass swephexp,
                                            jdouble tjdut, jdoubleArray geoposArray, jdoubleArray datmArray,
                                            jdoubleArray dobsArray, jobject objectNameBuilder, jint helflag,
                                            jdoubleArray dretArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(geoposArray, geopos, 3, 3, 0, ERR)
    DBL_ARG(datmArray, datm, 4, 8, 0, ERR)
    DBL_ARG(dobsArray, dobs, 6, 8, 0, ERR)
    DBL_ARG(dretArray, dret, 8, 50, 0, ERR)

    jstring objectName = getBuilderString(env, objectNameBuilder);
    GET_STRING_UTF_CHARS(isCopy, objectName, objectname)
    CPY_CSTRING_TO_CHARS(objectname, object_name)

    int32 retc = swe_vis_limit_mag(tjdut, geopos, datm, dobs, object_name, helflag, dret, serr);

    BUILDER_APPEND_IF_DIFF(objectNameBuilder, objectname, object_name)
    DBL_PUT(datmArray, datm)
    DBL_PUT(dobsArray, dobs)
    DBL_PUT(dretArray, dret)
    RLZ_STRING_UTF_CHARS(isCopy, objectName, objectname)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * int32 swe_heliacal_angle(double tjdut, double *dgeo, double *datm, double *dobs,
 *      int32 helflag, double mag, double azi_obj, double azi_sun, double azi_moon,
 *          double alt_moon, double *dret, char *serr);
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_heliacal_angle
 * Signature: (D[D[D[DIDDDDD[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1heliacal_1angle(JNIEnv *env, jclass swephexp,
                                            jdouble tjdut, jdoubleArray dgeoArray,
                                            jdoubleArray datmArray, jdoubleArray dobsArray, jint helflag,
                                            jdouble mag, jdouble azi_obj, jdouble azi_sun, jdouble azi_moon,
                                            jdouble alt_moon, jdoubleArray dretArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(dgeoArray, dgeo, 3, 3, 0, ERR)
    DBL_ARG(datmArray, datm, 4, 8, 0, ERR)
    DBL_ARG(dobsArray, dobs, 6, 8, 0, ERR)
    DBL_ARG(dretArray, dret, 3, 50, 0, ERR)

    int32 retc = swe_heliacal_angle(tjdut, dgeo, datm, dobs,helflag, mag, azi_obj,
                                    azi_sun, azi_moon,alt_moon, dret, serr);
    DBL_PUT(datmArray, datm)
    DBL_PUT(dobsArray, dobs)
    DBL_PUT(dretArray, dret)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * int32 swe_topo_arcus_visionis(double tjdut, double *dgeo, double *datm, double *dobs,
 *      int32 helflag, double mag, double azi_obj, double alt_obj, double azi_sun,
 *          double azi_moon, double alt_moon, double *dret, char *serr);
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_topo_arcus_visionis
 * Signature: (D[D[D[DIDDDDDD[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1topo_1arcus_1visionis(JNIEnv *env, jclass swephexp,
                                                  jdouble tjdut, jdoubleArray dgeoArray,
                                                  jdoubleArray datmArray, jdoubleArray dobsArray,
                                                  jint helflag, jdouble mag, jdouble azi_obj, jdouble alt_obj,
                                                  jdouble azi_sun, jdouble azi_moon, jdouble alt_moon,
                                                  jdoubleArray dretArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(dgeoArray, dgeo, 3, 3, 0, ERR)
    DBL_ARG(datmArray, datm, 4, 8, 0, ERR)
    DBL_ARG(dobsArray, dobs, 6, 8, 0, ERR)
    DBL_ARG(dretArray, dret, 1, 50, 0, ERR)

    int32 retc = swe_topo_arcus_visionis(tjdut, dgeo, datm, dobs,helflag, mag, azi_obj,
                                         alt_obj, azi_sun,azi_moon, alt_moon, dret, serr);
    DBL_PUT(datmArray, datm)
    DBL_PUT(dobsArray, dobs)
    DBL_PUT(dretArray, dret)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * void swe_set_astro_models(char *samod, int32 iflag)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_set_astro_models
 * Signature: (Ljava/lang/StringBuilder;I)V
 */
JNIEXPORT void JNICALL
Java_swisseph_SwephExp_swe_1set_1astro_1models(JNIEnv *env, jclass swephexp,
                                               jobject samodBuilder, jint iflag) {
    jstring samodObject = getBuilderString(env, samodBuilder);
    GET_STRING_UTF_CHARS(isCopy, samodObject, samodobject)
    CPY_CSTRING_TO_CHARS(samodobject, samod_object)

    swe_set_astro_models(samod_object, iflag);

    BUILDER_APPEND_IF_DIFF(samodBuilder, samodobject, samod_object)
    RLZ_STRING_UTF_CHARS(isCopy, samodObject, samodobject)
}

/*
 * void swe_get_astro_models(char *samod, char *sdet, int32 iflag)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_get_astro_models
 * Signature: (Ljava/lang/StringBuilder;Ljava/lang/StringBuilder;I)V
 */
JNIEXPORT void JNICALL
Java_swisseph_SwephExp_swe_1get_1astro_1models(JNIEnv *env, jclass swephexp,
                                               jobject samodBuilder, jobject sdetBuilder, jint iflag) {
    jstring samodObject = getBuilderString(env, samodBuilder);
    GET_STRING_UTF_CHARS(isCopy1, samodObject, samodobject)
    CPY_CSTRING_TO_CHARS(samodobject, samod_object)

    jstring sdetObject = getBuilderString(env, sdetBuilder);
    GET_STRING_UTF_CHARS(isCopy2, sdetObject, sdetobject)
    /* AS_MAXCH (256) is not enough here - swephlib.c's swe_get_astro_models()
     * sprintf()s/strcat()s the JPL/tidal line plus one line per model group into
     * sdet unconditionally, already ~500 bytes before "list all models" (samod
     * containing '+') multiplies it further; swetest.c itself uses smod[2000]. */
    CPY_CSTRING_TO_CHARS_SIZED(sdetobject, sdet_object, 4096)

    swe_get_astro_models(samod_object, sdet_object, iflag);

    BUILDER_APPEND_IF_DIFF(samodBuilder, samodobject, samod_object)
    BUILDER_APPEND_IF_DIFF(sdetBuilder, sdetobject, sdet_object)

    RLZ_STRING_UTF_CHARS(isCopy1, samodObject, samodobject)
    RLZ_STRING_UTF_CHARS(isCopy2, sdetObject, sdetobject)
}

/*
 * char* swe_version(char *)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_version
 * Signature: ()Ljava/lang/String;
 */
JNIEXPORT jstring JNICALL
Java_swisseph_SwephExp_swe_1version(JNIEnv *env, jclass swephexp) {
    char s[AS_MAXCH];
    return newJString(env, swe_version(s));
}

/*
 * int32 swe_get_denum(void)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_get_denum
 * Signature: ()I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1get_1denum(JNIEnv *env, jclass swephexp) {
    return swe_get_denum();
}

/*
 * char * swe_get_library_path(char *)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_get_library_path
 * Signature: ()Ljava/lang/String;
 */
JNIEXPORT jstring JNICALL
Java_swisseph_SwephExp_swe_1get_1library_1path(JNIEnv *env, jclass swephexp) {
    char s[AS_MAXCH];
    return newJString(env, swe_get_library_path(s));
}

/*
 * int swe_calc(double tjd, int ipl, int32 iflag, double *xx, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_calc
 * Signature: (DII[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1calc(JNIEnv *env, jclass swephexp, jdouble tjd, jint ipl,
                                 jint iflag, jdoubleArray xxArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(xxArray, xx, 6, 6, 0, ERR)

    int32 retc = swe_calc(tjd, ipl, iflag, xx, serr);

    DBL_PUT(xxArray, xx)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * Class:     swisseph_SwephExp
 * Method:    swe_calc_ut
 * Signature: (DII[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1calc_1ut(JNIEnv *env, jclass swephexp, jdouble tjd_ut, jint ipl,
                                     jint iflag, jdoubleArray xxArray, jobject errBuilder) {

    DEFINE_CHAR_SERR
    DBL_ARG(xxArray, xx, 6, 6, 0, ERR)

    int32 retc = swe_calc_ut(tjd_ut, ipl, iflag, xx, serr);

    DBL_PUT(xxArray, xx)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * int32 swe_calc_pctr(double tjd, int32 ipl, int32 iplctr, int32 iflag, double *xxret, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_calc_pctr
 * Signature: (DIII[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1calc_1pctr(JNIEnv *env, jclass swephexp, jdouble tjd, jint ipl,
                                       jint iplctr, jint iflag, jdoubleArray xxretArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(xxretArray, xxret, 6, 6, 0, ERR)

    int32 retc = swe_calc_pctr(tjd, ipl, iplctr, iflag, xxret, serr);

    DBL_PUT(xxretArray, xxret)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * int32 swe_fixstar(char *star, double tjd, int32 iflag,double *xx,char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_fixstar
 * Signature: (Ljava/lang/StringBuilder;DI[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1fixstar(JNIEnv *env, jclass swephexp, jobject starNameBuilder, jdouble tjd,
                                    jint iflag, jdoubleArray xxArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(xxArray, xx, 6, 6, 0, ERR)

    jstring starName = getBuilderString(env, starNameBuilder);
    GET_STRING_UTF_CHARS(isCopy, starName, starname)
    CPY_CSTRING_TO_CHARS(starname, star_name)

    int32 retc = swe_fixstar(star_name, tjd, iflag, xx, serr);

    BUILDER_APPEND_IF_DIFF(starNameBuilder, starname, star_name)

    DBL_PUT(xxArray, xx)
    RLZ_STRING_UTF_CHARS(isCopy, starName, starname)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * int32 swe_fixstar_ut(char *star, double tjd_ut, int32 iflag, double *xx, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_fixstar_ut
 * Signature: (Ljava/lang/StringBuilder;DI[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1fixstar_1ut(JNIEnv *env, jclass swephexp, jobject starNameBuilder, jdouble tjd_ut,
                                        jint iflag, jdoubleArray xxArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(xxArray, xx, 6, 6, 0, ERR)

    jstring starName = getBuilderString(env, starNameBuilder);
    GET_STRING_UTF_CHARS(isCopy, starName, starname)
    CPY_CSTRING_TO_CHARS(starname, star_name)

    int32 retc = swe_fixstar_ut(star_name, tjd_ut, iflag, xx, serr);

    BUILDER_APPEND_IF_DIFF(starNameBuilder, starname, star_name)

    DBL_PUT(xxArray, xx)
    RLZ_STRING_UTF_CHARS(isCopy, starName, starname)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * int32 swe_fixstar_mag(char *star, double *mag, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_fixstar_mag
 * Signature: (Ljava/lang/StringBuilder;[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1fixstar_1mag(JNIEnv *env, jclass swephexp, jobject starNameBuilder,
                                         jdoubleArray magArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(magArray, mag, 1, 1, 0, ERR)

    jstring starName = getBuilderString(env, starNameBuilder);
    GET_STRING_UTF_CHARS(isCopy, starName, starname)
    CPY_CSTRING_TO_CHARS(starname, star_name)

    int32 retc = swe_fixstar_mag(star_name, mag, serr);

    BUILDER_APPEND_IF_DIFF(starNameBuilder, starname, star_name)

    DBL_PUT(magArray, mag)
    RLZ_STRING_UTF_CHARS(isCopy, starName, starname)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 *  int32 swe_fixstar2(char *star, double tjd, int32 iflag,double *xx,char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_fixstar2
 * Signature: (Ljava/lang/StringBuilder;DI[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1fixstar2(JNIEnv *env, jclass swephexp, jobject starNameBuilder, jdouble tjd,
                                     jint iflag, jdoubleArray xxArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(xxArray, xx, 6, 6, 0, ERR)

    jstring starName = getBuilderString(env, starNameBuilder);
    GET_STRING_UTF_CHARS(isCopy, starName, starname)
    CPY_CSTRING_TO_CHARS(starname, star_name)

    int32 retc = swe_fixstar2(star_name, tjd, iflag, xx, serr);

    BUILDER_APPEND_IF_DIFF(starNameBuilder, starname, star_name)

    DBL_PUT(xxArray, xx)
    RLZ_STRING_UTF_CHARS(isCopy, starName, starname)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * int32 swe_fixstar2_ut(char *star, double tjd_ut, int32 iflag, double *xx, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_fixstar2_ut
 * Signature: (Ljava/lang/StringBuilder;DI[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1fixstar2_1ut(JNIEnv *env, jclass swephexp, jobject starNameBuilder, jdouble tjd_ut,
                                         jint iflag, jdoubleArray xxArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(xxArray, xx, 6, 6, 0, ERR)

    jstring starName = getBuilderString(env, starNameBuilder);
    GET_STRING_UTF_CHARS(isCopy, starName, starname)
    CPY_CSTRING_TO_CHARS(starname, star_name)

    int32 retc = swe_fixstar2_ut(star_name, tjd_ut, iflag, xx, serr);

    BUILDER_APPEND_IF_DIFF(starNameBuilder, starname, star_name)

    DBL_PUT(xxArray, xx)
    RLZ_STRING_UTF_CHARS(isCopy, starName, starname)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * int32 swe_fixstar2_mag(char *star, double *mag, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_fixstar2_mag
 * Signature: (Ljava/lang/StringBuilder;[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1fixstar2_1mag(JNIEnv *env, jclass swephexp, jobject starNameBuilder,
                                          jdoubleArray magArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(magArray, mag, 1, 1, 0, ERR)

    jstring starName = getBuilderString(env, starNameBuilder);
    GET_STRING_UTF_CHARS(isCopy, starName, starname)
    CPY_CSTRING_TO_CHARS(starname, star_name)

    int32 retc = swe_fixstar2_mag(star_name, mag, serr);

    BUILDER_APPEND_IF_DIFF(starNameBuilder, starname, star_name)

    DBL_PUT(magArray, mag)
    RLZ_STRING_UTF_CHARS(isCopy, starName, starname)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * Class:     swisseph_SwephExp
 * Method:    swe_close
 * Signature: ()V
 */
JNIEXPORT void JNICALL
Java_swisseph_SwephExp_swe_1close(JNIEnv *env, jclass swephexp) {
    swe_close();
}

/*
 * Class:     swisseph_SwephExp
 * Method:    swe_set_ephe_path
 * Signature: (Ljava/lang/String;)V
 */
JNIEXPORT void JNICALL
Java_swisseph_SwephExp_swe_1set_1ephe_1path(JNIEnv *env, jclass swephexp, jstring jEphePath) {
    GET_STRING_PATH_CHARS(isCopy, jEphePath, ephePath)
    //CPY_CSTRING_TO_CHARS(ephePath, ephe_path) SINCE: 2.10.03

    swe_set_ephe_path(ephePath);

    RLZ_STRING_UTF_CHARS(isCopy, jEphePath, ephePath)
}

/*
 * Class:     swisseph_SwephExp
 * Method:    swe_set_jpl_file
 * Signature: (Ljava/lang/String;)V
 */
JNIEXPORT void JNICALL
Java_swisseph_SwephExp_swe_1set_1jpl_1file(JNIEnv *env, jclass swephexp, jstring jplPath) {
    /* swe_set_jpl_file() starts with strlen(fname), so NULL would take the whole VM down.
     * The pure-Java engine throws NullPointerException for null; do the same. */
    if (NULL == jplPath) {
        jclass npe = (*env)->FindClass(env, "java/lang/NullPointerException");
        if (NULL != npe) (*env)->ThrowNew(env, npe, "swe_set_jpl_file: fname is null");
        return;
    }

    GET_STRING_PATH_CHARS(isCopy, jplPath, jplFile)
    //CPY_CSTRING_TO_CHARS(jplFile, fname) SINCE: 2.10.03

    swe_set_jpl_file(jplFile);

    RLZ_STRING_UTF_CHARS(isCopy, jplPath, jplFile)
}

/*
 * Class:     swisseph_SwephExp
 * Method:    swe_get_planet_name
 * Signature: (I)Ljava/lang/String;
 */
JNIEXPORT jstring JNICALL
Java_swisseph_SwephExp_swe_1get_1planet_1name(JNIEnv *env, jclass swephexp, jint ipl) {
    char s[AS_MAXCH];
    jstring result = NULL;
    const char *pname = swe_get_planet_name(ipl, s);
    if (NULL != pname) result = newJString(env, pname);
    return result;
}

/*
 * Class:     swisseph_SwephExp
 * Method:    swe_set_topo
 * Signature: (DDD)V
 */
JNIEXPORT void JNICALL
Java_swisseph_SwephExp_swe_1set_1topo(JNIEnv *env, jclass swephexp, jdouble geolon, jdouble geolat, jdouble geoalt) {
    swe_set_topo(geolon, geolat, geoalt);
}

/*
 * void swe_set_sid_mode(int32 sid_mode, double t0, double ayan_t0)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_set_sid_mode
 * Signature: (IDD)V
 */
JNIEXPORT void JNICALL
Java_swisseph_SwephExp_swe_1set_1sid_1mode(JNIEnv *env, jclass swephexp, jint sid_mode, jdouble t0, jdouble ayan_t0) {
    swe_set_sid_mode(sid_mode, t0, ayan_t0);
}

/*
 * int32 swe_get_ayanamsa_ex(double tjd_et, int32 iflag, double *daya, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_get_ayanamsa_ex
 * Signature: (DI[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1get_1ayanamsa_1ex(JNIEnv *env, jclass swephexp, jdouble tjd_et, jint iflag,
                                              jdoubleArray dayaArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(dayaArray, daya, 1, 1, 0, ERR)

    int32 retc = swe_get_ayanamsa_ex(tjd_et, iflag, daya, serr);

    DBL_PUT(dayaArray, daya)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/* int32 swe_get_ayanamsa_ex_ut(double tjd_ut, int32 iflag, double *daya, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_get_ayanamsa_ex_ut
 * Signature: (DI[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1get_1ayanamsa_1ex_1ut(JNIEnv *env, jclass swephexp, jdouble tjd_ut, jint iflag,
                                                  jdoubleArray dayaArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(dayaArray, daya, 1, 1, 0, ERR)

    int32 retc = swe_get_ayanamsa_ex_ut(tjd_ut, iflag, daya, serr);

    DBL_PUT(dayaArray, daya)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * Class:     swisseph_SwephExp
 * Method:    swe_get_ayanamsa
 * Signature: (D)D
 */
JNIEXPORT jdouble JNICALL
Java_swisseph_SwephExp_swe_1get_1ayanamsa(JNIEnv *env, jclass swephexp, jdouble tjd_et) {
    return swe_get_ayanamsa(tjd_et);
}

/*
 * Class:     swisseph_SwephExp
 * Method:    swe_get_ayanamsa_ut
 * Signature: (D)D
 */
JNIEXPORT jdouble JNICALL
Java_swisseph_SwephExp_swe_1get_1ayanamsa_1ut(JNIEnv *env, jclass swephexp, jdouble tjd_ut) {
    return swe_get_ayanamsa_ut(tjd_ut);
}

/*
 * Class:     swisseph_SwephExp
 * Method:    swe_get_ayanamsa_name
 * Signature: (I)Ljava/lang/String;
 */
JNIEXPORT jstring JNICALL
Java_swisseph_SwephExp_swe_1get_1ayanamsa_1name(JNIEnv *env, jclass swephexp, jint isidmode) {
    jstring result = NULL;
    const char *name = swe_get_ayanamsa_name(isidmode);
    if (NULL != name) result = newJString(env, name);
    return result;
}

/*
 * const char * swe_get_current_file_data(int ifno, double *tfstart, double *tfend, int *denum)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_get_current_file_data
 * Signature: (I[D[D[I)Ljava/lang/String;
 */
JNIEXPORT jstring JNICALL
Java_swisseph_SwephExp_swe_1get_1current_1file_1data(JNIEnv *env, jclass swephexp, jint ifno,
                                                     jdoubleArray tfstartArray, jdoubleArray tfendArray,
                                                     jintArray denumArray) {
    DBL_ARG(tfstartArray, tfstart, 1, 1, 0, NULL)
    DBL_ARG(tfendArray, tfend, 1, 1, 0, NULL)

    int32 sweph_denum[1] = {0};
    jstring result = NULL;
    const char *data = swe_get_current_file_data(ifno, tfstart, tfend, &sweph_denum[0]);
    if (NULL != data) result = newJString(env, data);
    PUT_INT_ARRAY(denumArray, sweph_denum, 1)

    DBL_PUT(tfstartArray, tfstart)
    DBL_PUT(tfendArray, tfend)

    return result;
}

/*
 * Class:     swisseph_SwephExp
 * Method:    swe_date_conversion
 * Signature: (IIIDC[D)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1date_1conversion(JNIEnv *env, jclass swephexp,
                                             jint y, jint m, jint d, jdouble utime,
                                             jchar calendarType, jdoubleArray tjdArray) {
    /* calendarType - g[regorian]|j[ulian] */
    /* utime - universal time in hours (decimal) */
    DBL_ARG(tjdArray, tjd, 1, 1, 0, ERR)

    int retc = swe_date_conversion(y, m, d, utime, calendarType, tjd);

    DBL_PUT(tjdArray, tjd)
    return retc;
}

/*
 * double swe_julday(int year, int month, int day, double hour, int gregflag)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_julday
 * Signature: (IIIDI)D
 */
JNIEXPORT jdouble JNICALL
Java_swisseph_SwephExp_swe_1julday(JNIEnv *env, jclass swephexp,
                                   jint year, jint month, jint day, jdouble hour, jint gregflag) {
    return swe_julday(year, month, day, hour, gregflag);
}

/*
 * Class:     swisseph_SwephExp
 * Method:    swe_revjul
 * Signature: (DI[I[D)V
 */
JNIEXPORT void JNICALL
Java_swisseph_SwephExp_swe_1revjul(JNIEnv *env, jclass swephexp, jdouble jd,
                                   jint gregflag, jintArray ymdArray, jdoubleArray utimeArray) {
    int ymd[3] = {0, 0, 0};
    double utimeLocal = 0;

    swe_revjul(jd, gregflag, &ymd[0], &ymd[1], &ymd[2], &utimeLocal);

    PUT_INT_ARRAY(ymdArray, ymd, 3)
    PUT_DBL_ARRAY(utimeArray, &utimeLocal, 1)
}

/*
 * Class:     swisseph_SwephExp
 * Method:    swe_utc_to_jd
 * Signature: (IIIIIDI[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1utc_1to_1jd(JNIEnv *env, jclass swephexp, jint iyear, jint imonth,
                                        jint iday, jint ihour, jint imin, jdouble dsec,
                                        jint gregflag, jdoubleArray dretArray,
                                        jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(dretArray, dret, 2, 2, 0, ERR)

    int32 retc = swe_utc_to_jd(iyear, imonth, iday, ihour, imin, dsec, gregflag, dret, serr);

    DBL_PUT(dretArray, dret)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * Class:     swisseph_SwephExp
 * Method:    swe_jdet_to_utc
 * Signature: (DI[I[D)V
 */
JNIEXPORT void JNICALL
Java_swisseph_SwephExp_swe_1jdet_1to_1utc(JNIEnv *env, jclass swephexp,
                                          jdouble tjd_et, jint gregflag, jintArray ymdhmArray,
                                          jdoubleArray dsecArray) {

    int32 ymdhm[5] = {0, 0, 0, 0, 0};
    double dsec = 0;
    swe_jdet_to_utc(tjd_et, gregflag, &ymdhm[0], &ymdhm[1],
                    &ymdhm[2], &ymdhm[3], &ymdhm[4], &dsec);

    PUT_INT_ARRAY(ymdhmArray, ymdhm, 5)
    PUT_DBL_ARRAY(dsecArray, &dsec, 1)
}

/*
 * Class:     swisseph_SwephExp
 * Method:    swe_jdut1_to_utc
 * Signature: (DI[I[D)V
 */
JNIEXPORT void JNICALL
Java_swisseph_SwephExp_swe_1jdut1_1to_1utc(JNIEnv *env, jclass swephexp,
                                           jdouble tjd_ut, jint gregflag, jintArray ymdhmArray,
                                           jdoubleArray dsecArray) {

    int32 ymdhm[5] = {0, 0, 0, 0, 0};
    double dsec = 0;
    swe_jdut1_to_utc(tjd_ut, gregflag, &ymdhm[0], &ymdhm[1],
                     &ymdhm[2], &ymdhm[3], &ymdhm[4], &dsec);

    PUT_INT_ARRAY(ymdhmArray, ymdhm, 5)
    PUT_DBL_ARRAY(dsecArray, &dsec, 1)
}

/*
 * Class:     swisseph_SwephExp
 * Method:    swe_utc_time_zone
 * Signature: (IIIIIDD[I[D)V
 */
JNIEXPORT void JNICALL
Java_swisseph_SwephExp_swe_1utc_1time_1zone(JNIEnv *env, jclass swephexp, jint iyear, jint imonth,
                                            jint iday, jint ihour, jint imin, jdouble dsec, jdouble d_timezone,
                                            jintArray ymdhmArray, jdoubleArray dsecArray) {

    int32 ymdhm[5] = {0, 0, 0, 0, 0};
    double dsecOutLocal = 0;
    swe_utc_time_zone(iyear, imonth, iday, ihour, imin, dsec, d_timezone, &ymdhm[0],
                      &ymdhm[1], &ymdhm[2], &ymdhm[3], &ymdhm[4], &dsecOutLocal);

    PUT_INT_ARRAY(ymdhmArray, ymdhm, 5)
    PUT_DBL_ARRAY(dsecArray, &dsecOutLocal, 1)
}

/*
 * Class:     swisseph_SwephExp
 * Method:    swe_houses
 * Signature: (DDDI[D[D)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1houses(JNIEnv *env, jclass swephexp, jdouble tjd_ut,
                                   jdouble geolat, jdouble geolon, jint hsys,
                                   jdoubleArray cuspsArray, jdoubleArray ascmcArray) {
    DBL_ARG(cuspsArray, cusps, (('G' == hsys || 'g' == hsys) ? 37 : 13), 40, 0, ERR)
    DBL_ARG(ascmcArray, ascmc, 10, 10, 0, ERR)

    int retc = swe_houses(tjd_ut, geolat, geolon, hsys, cusps, ascmc);

    DBL_PUT(cuspsArray, cusps)
    DBL_PUT(ascmcArray, ascmc)
    return retc;
}

/*
 * Class:     swisseph_SwephExp
 * Method:    swe_houses_ex
 * Signature: (DIDDI[D[D)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1houses_1ex(JNIEnv *env, jclass swephexp, jdouble tjd_ut,
                                       jint iflag, jdouble geolat, jdouble geolon, jint hsys,
                                       jdoubleArray cuspsArray, jdoubleArray ascmcArray) {
    DBL_ARG(cuspsArray, cusps, (('G' == hsys || 'g' == hsys) ? 37 : 13), 40, 0, ERR)
    DBL_ARG(ascmcArray, ascmc, 10, 10, 0, ERR)

    int retc = swe_houses_ex(tjd_ut, iflag, geolat, geolon, hsys, cusps, ascmc);

    DBL_PUT(cuspsArray, cusps)
    DBL_PUT(ascmcArray, ascmc)
    return retc;
}

/*
 * int swe_houses_ex2(double tjd_ut, int32 iflag, double geolat, double geolon, int hsys,
 *      double *cusps, double *ascmc, double *cusp_speed, double *ascmc_speed, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_houses_ex2
 * Signature: (DIDDI[D[D[D[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1houses_1ex2(JNIEnv *env, jclass swephexp,
                                        jdouble tjd_ut, jint iflag, jdouble geolat, jdouble geolon,
                                        jint hsys, jdoubleArray cuspsArray,
                                        jdoubleArray ascmcArray, jdoubleArray cuspSpeedArray,
                                        jdoubleArray ascmcSpeedArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(cuspsArray, cusps, (('G' == hsys || 'g' == hsys) ? 37 : 13), 40, 0, ERR)
    DBL_ARG(ascmcArray, ascmc, 10, 10, 0, ERR)
    DBL_ARG(cuspSpeedArray, cusp_speed, (('G' == hsys || 'g' == hsys) ? 37 : 13), 40, 1, ERR)
    DBL_ARG(ascmcSpeedArray, ascmc_speed, 10, 10, 1, ERR)

    int retc = swe_houses_ex2(tjd_ut, iflag, geolat, geolon, hsys, cusps, ascmc, cusp_speed, ascmc_speed, serr);

    DBL_PUT(cuspsArray, cusps)
    DBL_PUT(ascmcArray, ascmc)
    DBL_PUT(cuspSpeedArray, cusp_speed)
    DBL_PUT(ascmcSpeedArray, ascmc_speed)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * int swe_houses_armc(double armc,double geolat,double eps,int hsys,double *cusp,double *ascmc)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_houses_armc
 * Signature: (DDDI[D[D)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1houses_1armc(JNIEnv *env, jclass swephexp,
                                         jdouble armc, jdouble geolat, jdouble eps, jint hsys,
                                         jdoubleArray cuspArray, jdoubleArray ascmcArray) {
    DBL_ARG(cuspArray, cusp, (('G' == hsys || 'g' == hsys) ? 37 : 13), 40, 0, ERR)
    DBL_ARG(ascmcArray, ascmc, 10, 10, 0, ERR)

    int retc = swe_houses_armc(armc, geolat, eps, hsys, cusp, ascmc);

    DBL_PUT(cuspArray, cusp)
    DBL_PUT(ascmcArray, ascmc)

    return retc;
}

/*
 * int swe_houses_armc_ex2(double armc, double geolat, double eps, int hsys, double *cusps,
 *      double *ascmc, double *cusp_speed, double *ascmc_speed, char *serr);
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_houses_armc_ex2
 * Signature: (DDDI[D[D[D[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1houses_1armc_1ex2(JNIEnv *env, jclass swephexp, jdouble armc, jdouble geolat,
                                              jdouble eps, jint hsys, jdoubleArray cuspsArray,
                                              jdoubleArray ascmcArray, jdoubleArray cuspSpeedArray,
                                              jdoubleArray ascmcSpeedArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(cuspsArray, cusps, (('G' == hsys || 'g' == hsys) ? 37 : 13), 40, 0, ERR)
    DBL_ARG(ascmcArray, ascmc, 10, 10, 0, ERR)
    DBL_ARG(cuspSpeedArray, cusp_speed, (('G' == hsys || 'g' == hsys) ? 37 : 13), 40, 1, ERR)
    DBL_ARG(ascmcSpeedArray, ascmc_speed, 10, 10, 1, ERR)

    int retc = swe_houses_armc_ex2(armc, geolat, eps, hsys, cusps, ascmc, cusp_speed, ascmc_speed, serr);

    DBL_PUT(cuspsArray, cusps)
    DBL_PUT(ascmcArray, ascmc)
    DBL_PUT(cuspSpeedArray, cusp_speed)
    DBL_PUT(ascmcSpeedArray, ascmc_speed)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * double swe_house_pos(double armc, double geolat, double eps, int hsys, double *xpin, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_house_pos
 * Signature: (DDDI[DLjava/lang/StringBuilder;)D
 */
JNIEXPORT jdouble JNICALL
Java_swisseph_SwephExp_swe_1house_1pos(JNIEnv *env, jclass swephexp, jdouble armc, jdouble geolat,
                                       jdouble eps, jint hsys, jdoubleArray xpinArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(xpinArray, xpin, 2, 2, 0, 0)

    double house_pos = swe_house_pos(armc, geolat, eps, hsys, xpin, serr);
    ERR_BUILDER_APPEND_IF_SERR
    return house_pos;
}

/*
 * Class:     swisseph_SwephExp
 * Method:    swe_house_name
 * Signature: (I)Ljava/lang/String;
 */
JNIEXPORT jstring JNICALL
Java_swisseph_SwephExp_swe_1house_1name(JNIEnv *env, jclass swephexp, jint hsys) {
    jstring result = NULL;
    const char *house_name = swe_house_name(hsys);
    if (NULL != house_name) result = newJString(env, house_name);
    return result;
}

/*
 * int32 swe_gauquelin_sector(double t_ut, int32 ipl, char *starname, int32 iflag, int32 imeth,
 *      double *geopos, double atpress, double attemp, double *dgsect, char *serr);
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_gauquelin_sector
 * Signature: (DILjava/lang/StringBuilder;II[DDD[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1gauquelin_1sector(JNIEnv *env, jclass swephexp, jdouble t_ut, jint ipl,
                                              jobject starNameBuilder, jint iflag, jint imeth,
                                              jdoubleArray geoposArray, jdouble atpress, jdouble attemp,
                                              jdoubleArray dgsectArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(geoposArray, geopos, 3, 3, 0, ERR)
    DBL_ARG(dgsectArray, dgsect, 1, 1, 0, ERR)

    jstring starName = getBuilderString(env, starNameBuilder);
    GET_STRING_UTF_CHARS(isCopy, starName, starname)
    CPY_CSTRING_TO_CHARS(starname, star_name)

    int32 retc = swe_gauquelin_sector(t_ut, ipl, star_name, iflag, imeth, geopos, atpress, attemp, dgsect, serr);

    BUILDER_APPEND_IF_DIFF(starNameBuilder, starname, star_name)
    DBL_PUT(dgsectArray, dgsect)
    RLZ_STRING_UTF_CHARS(isCopy, starName, starname)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * int32 swe_sol_eclipse_where(double tjd, int32 ifl, double *geopos, double *attr, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_sol_eclipse_where
 * Signature: (DI[D[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1sol_1eclipse_1where(JNIEnv *env, jclass swephexp, jdouble tjd, jint ifl,
                                                jdoubleArray geoposArray, jdoubleArray attrArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(geoposArray, geopos, 2, 10, 0, ERR)
    DBL_ARG(attrArray, attr, 20, 20, 0, ERR)

    int32 retc = swe_sol_eclipse_where(tjd, ifl, geopos, attr, serr);

    DBL_PUT(geoposArray, geopos)
    DBL_PUT(attrArray, attr)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * int32 swe_lun_occult_where(double tjd, int32 ipl, char *starname, int32 ifl, double *geopos, double *attr, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_lun_occult_where
 * Signature: (DILjava/lang/StringBuilder;I[D[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1lun_1occult_1where(JNIEnv *env, jclass swephexp, jdouble tjd, jint ipl,
                                               jobject starNameBuilder, jint ifl, jdoubleArray geoposArray,
                                               jdoubleArray attrArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(geoposArray, geopos, 2, 10, 0, ERR)
    DBL_ARG(attrArray, attr, 20, 20, 0, ERR)

    jstring starName = getBuilderString(env, starNameBuilder);
    GET_STRING_UTF_CHARS(isCopy, starName, starname)
    CPY_CSTRING_TO_CHARS(starname, star_name)

    int32 retc = swe_lun_occult_where(tjd, ipl, star_name, ifl, geopos, attr, serr);

    BUILDER_APPEND_IF_DIFF(starNameBuilder, starname, star_name)

    DBL_PUT(geoposArray, geopos)
    DBL_PUT(attrArray, attr)
    RLZ_STRING_UTF_CHARS(isCopy, starName, starname)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * int32 swe_sol_eclipse_how(double tjd, int32 ifl, double *geopos, double *attr, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_sol_eclipse_how
 * Signature: (DI[D[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1sol_1eclipse_1how(JNIEnv *env, jclass swephexp, jdouble tjd, jint ifl,
                                              jdoubleArray geoposArray, jdoubleArray attrArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(geoposArray, geopos, 3, 3, 0, ERR)
    DBL_ARG(attrArray, attr, 20, 20, 0, ERR)

    int32 retc = swe_sol_eclipse_how(tjd, ifl, geopos, attr, serr);
    DBL_PUT(attrArray, attr)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * Class:     swisseph_SwephExp
 * Method:    swe_sol_eclipse_when_loc
 * Signature: (DI[D[D[DILjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1sol_1eclipse_1when_1loc(JNIEnv *env, jclass swephexp, jdouble tjd_start,
                                                    jint ifl, jdoubleArray geoposArray, jdoubleArray tretArray,
                                                    jdoubleArray attrArray, jint backward, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(geoposArray, geopos, 3, 3, 0, ERR)
    DBL_ARG(tretArray, tret, 10, 10, 0, ERR)
    DBL_ARG(attrArray, attr, 20, 20, 0, ERR)

    int32 retc = swe_sol_eclipse_when_loc(tjd_start, ifl, geopos, tret, attr, backward, serr);
    DBL_PUT(tretArray, tret)
    DBL_PUT(attrArray, attr)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * int32 swe_lun_occult_when_loc(double tjd_start, int32 ipl, char *starname, int32 ifl,
 *      double *geopos, double *tret, double *attr, int32 backward, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_lun_occult_when_loc
 * Signature: (DILjava/lang/StringBuilder;I[D[D[DILjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1lun_1occult_1when_1loc(JNIEnv *env, jclass swephexp, jdouble tjd_start, jint ipl,
                                                   jobject starNameBuilder, jint ifl, jdoubleArray geoposArray,
                                                   jdoubleArray tretArray, jdoubleArray attrArray,
                                                   jint backward, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(geoposArray, geopos, 3, 3, 0, ERR)
    DBL_ARG(tretArray, tret, 10, 10, 0, ERR)
    DBL_ARG(attrArray, attr, 20, 20, 0, ERR)

    jstring starName = getBuilderString(env, starNameBuilder);
    GET_STRING_UTF_CHARS(isCopy, starName, starname)
    CPY_CSTRING_TO_CHARS(starname, star_name)

    int32 retc = swe_lun_occult_when_loc(tjd_start, ipl, star_name, ifl, geopos, tret, attr, backward, serr);

    BUILDER_APPEND_IF_DIFF(starNameBuilder, starname, star_name)
    DBL_PUT(tretArray, tret)
    DBL_PUT(attrArray, attr)
    RLZ_STRING_UTF_CHARS(isCopy, starName, starname)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * Class:     swisseph_SwephExp
 * Method:    swe_sol_eclipse_when_glob
 * Signature: (DII[DILjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1sol_1eclipse_1when_1glob(JNIEnv *env, jclass swephexp,
                                                     jdouble tjd_start, jint ifl, jint ifltype,
                                                     jdoubleArray tretArray, jint backward,
                                                     jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(tretArray, tret, 10, 10, 0, ERR)

    int32 retc = swe_sol_eclipse_when_glob(tjd_start, ifl, ifltype, tret, backward, serr);

    DBL_PUT(tretArray, tret)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * int32 swe_lun_occult_when_glob(double tjd_start, int32 ipl, char *starname, int32 ifl,
 *      int32 ifltype,double *tret, int32 backward, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_lun_occult_when_glob
 * Signature: (DILjava/lang/StringBuilder;II[DILjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1lun_1occult_1when_1glob(JNIEnv *env, jclass swephexp, jdouble tjd_start, jint ipl,
                                                    jobject starNameBuilder, jint ifl, jint ifltype,
                                                    jdoubleArray tretArray, jint backward, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(tretArray, tret, 10, 10, 0, ERR)

    jstring starName = getBuilderString(env, starNameBuilder);
    GET_STRING_UTF_CHARS(isCopy, starName, starname)
    CPY_CSTRING_TO_CHARS(starname, star_name)

    int32 retc = swe_lun_occult_when_glob(tjd_start, ipl, star_name, ifl, ifltype, tret, backward, serr);

    BUILDER_APPEND_IF_DIFF(starNameBuilder, starname, star_name)

    DBL_PUT(tretArray, tret)
    RLZ_STRING_UTF_CHARS(isCopy, starName, starname)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * int32 swe_lun_eclipse_how(double tjd_ut,int32 ifl,double *geopos,double *attr,char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_lun_eclipse_how
 * Signature: (DI[D[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1lun_1eclipse_1how(JNIEnv *env, jclass swephexp, jdouble tjd_ut, jint ifl,
                                              jdoubleArray geoposArray, jdoubleArray attrArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(geoposArray, geopos, 3, 3, 1, ERR)
    DBL_ARG(attrArray, attr, 20, 20, 0, ERR)

    int32 retc = swe_lun_eclipse_how(tjd_ut, ifl, geopos, attr, serr);
    DBL_PUT(attrArray, attr)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * Class:     swisseph_SwephExp
 * Method:    swe_lun_eclipse_when
 * Signature: (DII[DILjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1lun_1eclipse_1when(JNIEnv *env, jclass swephexp, jdouble tjd_start,
                                               jint ifl, jint ifltype, jdoubleArray tretArray,
                                               jint backward, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(tretArray, tret, 10, 10, 0, ERR)

    int32 retc = swe_lun_eclipse_when(tjd_start, ifl, ifltype, tret, backward, serr);

    DBL_PUT(tretArray, tret)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * Class:     swisseph_SwephExp
 * Method:    swe_lun_eclipse_when_loc
 * Signature: (DI[D[D[DILjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1lun_1eclipse_1when_1loc(JNIEnv *env, jclass swephexp, jdouble tjd_start,
                                                    jint ifl, jdoubleArray geoposArray, jdoubleArray tretArray,
                                                    jdoubleArray attrArray, jint backward, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(geoposArray, geopos, 3, 3, 0, ERR)
    DBL_ARG(tretArray, tret, 10, 10, 0, ERR)
    DBL_ARG(attrArray, attr, 20, 20, 0, ERR)

    int32 retc = swe_lun_eclipse_when_loc(tjd_start, ifl, geopos, tret, attr, backward, serr);
    DBL_PUT(tretArray, tret)
    DBL_PUT(attrArray, attr)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * int32 swe_pheno(double tjd, int32 ipl, int32 iflag, double *attr, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_pheno
 * Signature: (DII[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1pheno(JNIEnv *env, jclass swephexp, jdouble tjd, jint ipl,
                                  jint iflag, jdoubleArray attrArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(attrArray, attr, 20, 20, 0, ERR)

    int32 retc = swe_pheno(tjd, ipl, iflag, attr, serr);

    DBL_PUT(attrArray, attr)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * int32 swe_pheno_ut(double tjd_ut, int32 ipl, int32 iflag, double *attr, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_pheno_ut
 * Signature: (DII[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1pheno_1ut(JNIEnv *env, jclass swephexp, jdouble tjd_ut, jint ipl,
                                      jint iflag, jdoubleArray attrArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(attrArray, attr, 20, 20, 0, ERR)

    int32 retc = swe_pheno_ut(tjd_ut, ipl, iflag, attr, serr);

    DBL_PUT(attrArray, attr)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * double swe_refrac(double inalt, double atpress, double attemp, int calc_flag)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_refrac
 * Signature: (DDDI)D
 */
JNIEXPORT jdouble JNICALL
Java_swisseph_SwephExp_swe_1refrac(JNIEnv *env, jclass swephexp, jdouble inalt,
                                   jdouble atpress, jdouble attemp, jint calc_flag) {
    return swe_refrac(inalt, atpress, attemp, calc_flag);
}

/*
 * double swe_refrac_extended(double inalt, double geoalt, double atpress,
 *      double attemp, double lapse_rate, int32 calc_flag, double *dret);
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_refrac_extended
 * Signature: (DDDDDI[D)D
 */
JNIEXPORT jdouble JNICALL
Java_swisseph_SwephExp_swe_1refrac_1extended(JNIEnv *env, jclass swephexp, jdouble inalt, jdouble geoalt,
                                             jdouble atpress, jdouble attemp, jdouble lapse_rate,
                                             jint calc_flag, jdoubleArray dretArray) {
    DBL_ARG(dretArray, dret, 4, 20, 1, 0)

    double rex = swe_refrac_extended(inalt, geoalt, atpress, attemp, lapse_rate, calc_flag, dret);

    DBL_PUT(dretArray, dret)
    return rex;
}

/*
 * void swe_set_lapse_rate(double lapse_rate)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_set_lapse_rate
 * Signature: (D)V
 */
JNIEXPORT void JNICALL
Java_swisseph_SwephExp_swe_1set_1lapse_1rate(JNIEnv *env, jclass swephexp, jdouble lapse_rate) {
    swe_set_lapse_rate(lapse_rate);
}

/*
 * void swe_azalt(double tjd_ut,int32 calc_flag,double *geopos,double atpress,double attemp,double *xin,double *xaz)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_azalt
 * Signature: (DI[DDD[D[D)V
 */
JNIEXPORT void JNICALL
Java_swisseph_SwephExp_swe_1azalt(JNIEnv *env, jclass swephexp, jdouble tjd_ut, jint calc_flag,
                                  jdoubleArray geoposArray, jdouble atpress, jdouble attemp,
                                  jdoubleArray xinArray, jdoubleArray xazArray) {
    DBL_ARG(geoposArray, geopos, 3, 3, 0, )
    DBL_ARG(xinArray, xin, 2, 3, 0, )
    DBL_ARG(xazArray, xaz, 3, 3, 0, )

    swe_azalt(tjd_ut, calc_flag, geopos, atpress, attemp, xin, xaz);
    DBL_PUT(xazArray, xaz)
}

/*
 * void swe_azalt_rev(double tjd_ut,int32 calc_flag,double *geopos,double *xin,double *xout);
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_azalt_rev
 * Signature: (DI[D[D[D)V
 */
JNIEXPORT void JNICALL
Java_swisseph_SwephExp_swe_1azalt_1rev(JNIEnv *env, jclass swephexp, jdouble tjd_ut, jint calc_flag,
                                       jdoubleArray geoposArray, jdoubleArray xinArray, jdoubleArray xoutArray) {
    DBL_ARG(geoposArray, geopos, 3, 3, 0, )
    DBL_ARG(xinArray, xin, 2, 2, 0, )
    DBL_ARG(xoutArray, xout, 2, 3, 0, )

    swe_azalt_rev(tjd_ut, calc_flag, geopos, xin, xout);
    DBL_PUT(xoutArray, xout)
}

/*
 * int32 swe_rise_trans_true_hor(double tjd_ut, int32 ipl, char *starname, int32 epheflag, int32 rsmi,
 *      double *geopos,double atpress, double attemp,double horhgt,double *tret,char *serr);
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_rise_trans_true_hor
 * Signature: (DILjava/lang/StringBuilder;II[DDDD[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1rise_1trans_1true_1hor(JNIEnv *env, jclass swephexp, jdouble tjd_ut, jint ipl,
                                                   jobject starNameBuilder, jint epheflag, jint rsmi,
                                                   jdoubleArray geoposArray, jdouble atpress, jdouble attemp,
                                                   jdouble horhgt, jdoubleArray tretArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(geoposArray, geopos, 3, 3, 0, ERR)
    DBL_ARG(tretArray, tret, 1, 2, 0, ERR)

    jstring starName = getBuilderString(env, starNameBuilder);
    GET_STRING_UTF_CHARS(isCopy, starName, starname)
    CPY_CSTRING_TO_CHARS(starname, star_name)

    int32 retc = swe_rise_trans_true_hor(tjd_ut, ipl, star_name, epheflag,
                                         rsmi, geopos, atpress, attemp, horhgt, tret, serr);

    BUILDER_APPEND_IF_DIFF(starNameBuilder, starname, star_name)
    DBL_PUT(tretArray, tret)
    RLZ_STRING_UTF_CHARS(isCopy, starName, starname)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * int32 swe_rise_trans(double tjd_ut, int32 ipl, char *starname, int32 epheflag, int32 rsmi,
 *      double *geopos, double atpress, double attemp, double *tret, char *serr);
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_rise_trans
 * Signature: (DILjava/lang/StringBuilder;II[DDD[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1rise_1trans(JNIEnv *env, jclass swephexp, jdouble tjd_ut, jint ipl,
                                        jobject starNameBuilder, jint epheflag, jint rsmi,
                                        jdoubleArray geoposArray, jdouble atpress,
                                        jdouble attemp, jdoubleArray tretArray,
                                        jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(geoposArray, geopos, 3, 3, 0, ERR)
    DBL_ARG(tretArray, tret, 1, 2, 0, ERR)

    jstring starName = getBuilderString(env, starNameBuilder);
    GET_STRING_UTF_CHARS(isCopy, starName, starname)
    CPY_CSTRING_TO_CHARS(starname, star_name)

    int32 retc = swe_rise_trans(tjd_ut, ipl, star_name, epheflag, rsmi, geopos, atpress, attemp, tret, serr);

    BUILDER_APPEND_IF_DIFF(starNameBuilder, starname, star_name)
    DBL_PUT(tretArray, tret)
    RLZ_STRING_UTF_CHARS(isCopy, starName, starname)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * int32 swe_nod_aps(double tjd_et, int32 ipl, int32 iflag, int32 method,
 *      double *xnasc, double *xndsc, double *xperi, double *xaphe, char *serr);
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_nod_aps
 * Signature: (DIII[D[D[D[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1nod_1aps(JNIEnv *env, jclass swephexp, jdouble tjd_et, jint ipl, jint iflag,
                                     jint method, jdoubleArray xnascArray, jdoubleArray xndscArray,
                                     jdoubleArray xperiArray, jdoubleArray xapheArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(xnascArray, xnasc, 6, 6, 1, ERR)
    DBL_ARG(xndscArray, xndsc, 6, 6, 1, ERR)
    DBL_ARG(xperiArray, xperi, 6, 6, 1, ERR)
    DBL_ARG(xapheArray, xaphe, 6, 6, 1, ERR)

    int32 retc = swe_nod_aps(tjd_et, ipl, iflag, method, xnasc, xndsc, xperi, xaphe, serr);

    DBL_PUT(xnascArray, xnasc)
    DBL_PUT(xndscArray, xndsc)
    DBL_PUT(xperiArray, xperi)
    DBL_PUT(xapheArray, xaphe)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * int32 swe_nod_aps_ut(double tjd_ut, int32 ipl, int32 iflag, int32 method,
 *      double *xnasc, double *xndsc, double *xperi, double *xaphe, char *serr);
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_nod_aps_ut
 * Signature: (DIII[D[D[D[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1nod_1aps_1ut(JNIEnv *env, jclass swephexp, jdouble tjd_ut, jint ipl, jint iflag,
                                         jint method, jdoubleArray xnascArray, jdoubleArray xndscArray,
                                         jdoubleArray xperiArray, jdoubleArray xapheArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(xnascArray, xnasc, 6, 6, 1, ERR)
    DBL_ARG(xndscArray, xndsc, 6, 6, 1, ERR)
    DBL_ARG(xperiArray, xperi, 6, 6, 1, ERR)
    DBL_ARG(xapheArray, xaphe, 6, 6, 1, ERR)

    int32 retc = swe_nod_aps_ut(tjd_ut, ipl, iflag, method, xnasc, xndsc, xperi, xaphe, serr);

    DBL_PUT(xnascArray, xnasc)
    DBL_PUT(xndscArray, xndsc)
    DBL_PUT(xperiArray, xperi)
    DBL_PUT(xapheArray, xaphe)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * int32 swe_get_orbital_elements(double tjd_et, int32 ipl, int32 iflag, double *dret, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_get_orbital_elements
 * Signature: (DII[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1get_1orbital_1elements(JNIEnv *env, jclass swephexp, jdouble tjd_et, jint ipl,
                                                   jint iflag, jdoubleArray dretArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(dretArray, dret, 17, 50, 0, ERR)

    int32 retc = swe_get_orbital_elements(tjd_et, ipl, iflag, dret, serr);

    DBL_PUT(dretArray, dret)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * int32 swe_orbit_max_min_true_distance(double tjd_et, int32 ipl, int32 iflag,
 *      double *dmax, double *dmin, double *dtrue, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_orbit_max_min_true_distance
 * Signature: (DII[D[D[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1orbit_1max_1min_1true_1distance(JNIEnv *env, jclass swephexp, jdouble tjd_et,
                                                            jint ipl, jint iflag, jdoubleArray dmaxArray,
                                                            jdoubleArray dminArray, jdoubleArray dtrueArray,
                                                            jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(dmaxArray, dmax, 1, 1, 0, ERR)
    DBL_ARG(dminArray, dmin, 1, 1, 0, ERR)
    DBL_ARG(dtrueArray, dtrue, 1, 1, 0, ERR)

    int32 retc = swe_orbit_max_min_true_distance(tjd_et, ipl, iflag, dmax, dmin, dtrue, serr);

    DBL_PUT(dmaxArray, dmax)
    DBL_PUT(dminArray, dmin)
    DBL_PUT(dtrueArray, dtrue)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * Class:     swisseph_SwephExp
 * Method:    swe_deltat
 * Signature: (D)D
 */
JNIEXPORT jdouble JNICALL
Java_swisseph_SwephExp_swe_1deltat(JNIEnv *env, jclass swephexp, jdouble tjd) {
    return swe_deltat(tjd);
}

/*
 * Class:     swisseph_SwephExp
 * Method:    swe_deltat_ex
 * Signature: (DILjava/lang/StringBuilder;)D
 */
JNIEXPORT jdouble JNICALL
Java_swisseph_SwephExp_swe_1deltat_1ex(JNIEnv *env, jclass swephexp,
                                       jdouble tjd, jint iflag, jobject errBuilder) {
    DEFINE_CHAR_SERR

    double deltat = swe_deltat_ex(tjd, iflag, serr);

    ERR_BUILDER_APPEND_IF_SERR
    return deltat;
}

/*
 * int32 swe_time_equ(double tjd, double *te, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_time_equ
 * Signature: (D[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1time_1equ(JNIEnv *env, jclass swephexp, jdouble tjd,
                                      jdoubleArray teArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(teArray, te, 1, 1, 0, ERR)

    int32 retc = swe_time_equ(tjd, te, serr);

    DBL_PUT(teArray, te)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * int32 swe_lmt_to_lat(double tjd_lmt, double geolon, double *tjd_lat, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_lmt_to_lat
 * Signature: (DD[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1lmt_1to_1lat(JNIEnv *env, jclass swephexp, jdouble tjd_lmt, jdouble geolon,
                                         jdoubleArray tjdLatArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(tjdLatArray, tjd_lat, 1, 1, 0, ERR)

    int32 retc = swe_lmt_to_lat(tjd_lmt, geolon, tjd_lat, serr);

    DBL_PUT(tjdLatArray, tjd_lat)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * int32 swe_lat_to_lmt(double tjd_lat, double geolon, double *tjd_lmt, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_lat_to_lmt
 * Signature: (DD[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1lat_1to_1lmt(JNIEnv *env, jclass swephexp, jdouble tjd_lat, jdouble geolon,
                                         jdoubleArray tjdLmtArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(tjdLmtArray, tjd_lmt, 1, 1, 0, ERR)

    int32 retc = swe_lat_to_lmt(tjd_lat, geolon, tjd_lmt, serr);

    DBL_PUT(tjdLmtArray, tjd_lmt)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * double swe_sidtime0(double tjd_ut, double eps, double nut)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_sidtime0
 * Signature: (DDD)D
 */
JNIEXPORT jdouble JNICALL
Java_swisseph_SwephExp_swe_1sidtime0(JNIEnv *env, jclass swephexp, jdouble tjd_ut, jdouble eps, jdouble nut) {
    return swe_sidtime0(tjd_ut, eps, nut);
}

/*
 * double swe_sidtime(double tjd_ut)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_sidtime
 * Signature: (D)D
 */
JNIEXPORT jdouble JNICALL
Java_swisseph_SwephExp_swe_1sidtime(JNIEnv *env, jclass swephexp, jdouble tjd_ut) {
    return swe_sidtime(tjd_ut);
}

/*
 * void swe_set_interpolate_nut(AS_BOOL do_interpolate)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_set_interpolate_nut
 * Signature: (I)V
 */
JNIEXPORT void JNICALL
Java_swisseph_SwephExp_swe_1set_1interpolate_1nut(JNIEnv *env, jclass swephexp, jint do_interpolate) {
    swe_set_interpolate_nut(do_interpolate);
}

/*
 * void swe_cotrans(double *xpo, double *xpn, double eps)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_cotrans
 * Signature: ([D[DD)V
 */
JNIEXPORT void JNICALL
Java_swisseph_SwephExp_swe_1cotrans(JNIEnv *env, jclass swephexp,
                                    jdoubleArray xpoArray, jdoubleArray xpnArray, jdouble eps) {
    DBL_ARG(xpoArray, xpo, 3, 3, 0, )
    DBL_ARG(xpnArray, xpn, 3, 3, 0, )

    swe_cotrans(xpo, xpn, eps);
    DBL_PUT(xpnArray, xpn)
}

/*
 * void swe_cotrans_sp(double *xpo, double *xpn, double eps)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_cotrans_sp
 * Signature: ([D[DD)V
 */
JNIEXPORT void JNICALL
Java_swisseph_SwephExp_swe_1cotrans_1sp(JNIEnv *env, jclass swephexp,
                                        jdoubleArray xpoArray, jdoubleArray xpnArray, jdouble eps) {
    DBL_ARG(xpoArray, xpo, 6, 6, 0, )
    DBL_ARG(xpnArray, xpn, 6, 6, 0, )

    swe_cotrans_sp(xpo, xpn, eps);
    DBL_PUT(xpnArray, xpn)
}

/*
 * double swe_get_tid_acc(void)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_get_tid_acc
 * Signature: ()D
 */
JNIEXPORT jdouble JNICALL
Java_swisseph_SwephExp_swe_1get_1tid_1acc(JNIEnv *env, jclass swephexp) {
    return swe_get_tid_acc();
}

/*
 * void swe_set_tid_acc(double t_acc)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_set_tid_acc
 * Signature: (D)V
 */
JNIEXPORT void JNICALL
Java_swisseph_SwephExp_swe_1set_1tid_1acc(JNIEnv *env, jclass swephexp, jdouble t_acc) {
    swe_set_tid_acc(t_acc);
}

/*
 * void swe_set_delta_t_userdef(double dt)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_set_delta_t_userdef
 * Signature: (D)V
 */
JNIEXPORT void JNICALL
Java_swisseph_SwephExp_swe_1set_1delta_1t_1userdef(JNIEnv *env, jclass swephexp, jdouble dt) {
    swe_set_delta_t_userdef(dt);
}

/*
 * double swe_degnorm(double x);
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_degnorm
 * Signature: (D)D
 */
JNIEXPORT jdouble JNICALL
Java_swisseph_SwephExp_swe_1degnorm(JNIEnv *env, jclass swephexp, jdouble x) {
    return swe_degnorm(x);
}

/*
 * double swe_radnorm(double x);
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_radnorm
 * Signature: (D)D
 */
JNIEXPORT jdouble JNICALL
Java_swisseph_SwephExp_swe_1radnorm(JNIEnv *env, jclass swephexp, jdouble x) {
    return swe_radnorm(x);
}

/*
 * double swe_rad_midp(double x1, double x0);
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_rad_midp
 * Signature: (DD)D
 */
JNIEXPORT jdouble JNICALL
Java_swisseph_SwephExp_swe_1rad_1midp(JNIEnv *env, jclass swephexp, jdouble x1, jdouble x0) {
    return swe_rad_midp(x1, x0);
}

/*
 * double swe_deg_midp(double x1, double x0);
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_deg_midp
 * Signature: (DD)D
 */
JNIEXPORT jdouble JNICALL
Java_swisseph_SwephExp_swe_1deg_1midp(JNIEnv *env, jclass swephexp, jdouble x1, jdouble x0) {
    return swe_deg_midp(x1, x0);
}

/*
 * void swe_split_deg(double ddeg, int32 roundflag, int32 *ideg, int32 *imin, int32 *isec, double *dsecfr, int32 *isgn)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_split_deg
 * Signature: (DI[I[D[I)V
 */
JNIEXPORT void JNICALL
Java_swisseph_SwephExp_swe_1split_1deg(JNIEnv *env, jclass swephexp, jdouble ddeg, jint roundflag,
                                       jintArray iDmsArray, jdoubleArray dSfrArray, jintArray iSgnArray) {

    int32 dmss[4] = {0, 0, 0, 0};
    double scfr[1] = {0};

    swe_split_deg(ddeg, roundflag, &dmss[0], &dmss[1], &dmss[2], &scfr[0], &dmss[3]);

    PUT_INT_ARRAY(iDmsArray, dmss, 3)
    PUT_INT_ARRAY(iSgnArray, &dmss[3], 1)
    PUT_DBL_ARRAY(dSfrArray, scfr, 1)
}

/*
 * double swe_solcross(double x2cross, double jd_et, int32 flag, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_solcross
 * Signature: (DDILjava/lang/StringBuilder;)D
 */
JNIEXPORT jdouble JNICALL
Java_swisseph_SwephExp_swe_1solcross(JNIEnv *env, jclass swephexp, jdouble x2cross, jdouble jd_et, jint flag, jobject errBuilder) {
    DEFINE_CHAR_SERR

    jdouble juldate = swe_solcross(x2cross, jd_et, flag, serr);

    ERR_BUILDER_APPEND_IF_SERR
    return juldate;
}

/*
 * double swe_solcross_ut(double x2cross, double jd_ut, int32 flag, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_solcross_ut
 * Signature: (DDILjava/lang/StringBuilder;)D
 */
JNIEXPORT jdouble JNICALL
Java_swisseph_SwephExp_swe_1solcross_1ut(JNIEnv *env, jclass swephexp, jdouble x2cross, jdouble jd_ut, jint flag, jobject errBuilder) {
    DEFINE_CHAR_SERR

    jdouble juldate = swe_solcross_ut(x2cross, jd_ut, flag, serr);

    ERR_BUILDER_APPEND_IF_SERR
    return juldate;
}

/*
 * double swe_mooncross(double x2cross, double jd_et, int flag, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_mooncross
 * Signature: (DDILjava/lang/StringBuilder;)D
 */
JNIEXPORT jdouble JNICALL
Java_swisseph_SwephExp_swe_1mooncross(JNIEnv *env, jclass swephexp, jdouble x2cross, jdouble jd_et, jint flag, jobject errBuilder) {
    DEFINE_CHAR_SERR

    jdouble juldate = swe_mooncross(x2cross, jd_et, flag, serr);

    ERR_BUILDER_APPEND_IF_SERR
    return juldate;
}

/*
 * double swe_mooncross_ut(double x2cross, double jd_ut, int flag, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_mooncross_ut
 * Signature: (DDILjava/lang/StringBuilder;)D
 */
JNIEXPORT jdouble JNICALL
Java_swisseph_SwephExp_swe_1mooncross_1ut(JNIEnv *env, jclass swephexp, jdouble x2cross, jdouble jd_ut, jint flag, jobject errBuilder) {
    DEFINE_CHAR_SERR

    jdouble juldate = swe_mooncross_ut(x2cross, jd_ut, flag, serr);

    ERR_BUILDER_APPEND_IF_SERR
    return juldate;
}

/*
 * double swe_mooncross_node(double jd_et, int flag, double *xlon, double *xla, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_mooncross_node
 * Signature: (DI[D[DLjava/lang/StringBuilder;)D
 */
JNIEXPORT jdouble JNICALL
Java_swisseph_SwephExp_swe_1mooncross_1node(JNIEnv *env, jclass swephexp, jdouble jd_et, jint flag,
                                            jdoubleArray xlonArray, jdoubleArray xlatArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(xlonArray, xlon, 1, 1, 0, 0)
    DBL_ARG(xlatArray, xlat, 1, 1, 0, 0)

    double juldate = swe_mooncross_node(jd_et, flag, xlon, xlat, serr);

    DBL_PUT(xlonArray, xlon)
    DBL_PUT(xlatArray, xlat)
    ERR_BUILDER_APPEND_IF_SERR
    return juldate;
}

/*
 * double swe_mooncross_node_ut(double jd_ut, int flag, double *xlon, double *xla, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_mooncross_node_ut
 * Signature: (DI[D[DLjava/lang/StringBuilder;)D
 */
JNIEXPORT jdouble JNICALL
Java_swisseph_SwephExp_swe_1mooncross_1node_1ut(JNIEnv *env, jclass swephexp, jdouble jd_ut, jint flag,
                                                jdoubleArray xlonArray, jdoubleArray xlatArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(xlonArray, xlon, 1, 1, 0, 0)
    DBL_ARG(xlatArray, xlat, 1, 1, 0, 0)

    double juldate = swe_mooncross_node_ut(jd_ut, flag, xlon, xlat, serr);

    DBL_PUT(xlonArray, xlon)
    DBL_PUT(xlatArray, xlat)
    ERR_BUILDER_APPEND_IF_SERR
    return juldate;
}

/*
 * int32 swe_helio_cross(int ipl, double x2cross, double jd_et, int iflag, int dir, double *jd_cross, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_helio_cross
 * Signature: (IDDII[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1helio_1cross(JNIEnv *env, jclass swephexp, jint ipl, jdouble x2cross, jdouble jd_et,
                                         jint iflag, jint dir, jdoubleArray jdCrossArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(jdCrossArray, jd_cross, 1, 1, 0, ERR)

    int32 retc = swe_helio_cross(ipl, x2cross, jd_et, iflag, dir, jd_cross, serr);

    DBL_PUT(jdCrossArray, jd_cross)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * int32 swe_helio_cross_ut(int32 ipl, double x2cross, double jd_ut, int32 iflag, int32 dir, double *jd_cross, char *serr)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_helio_cross_ut
 * Signature: (IDDII[DLjava/lang/StringBuilder;)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1helio_1cross_1ut(JNIEnv *env, jclass swephexp, jint ipl, jdouble x2cross, jdouble jd_ut,
                                         jint iflag, jint dir, jdoubleArray jdCrossArray, jobject errBuilder) {
    DEFINE_CHAR_SERR
    DBL_ARG(jdCrossArray, jd_cross, 1, 1, 0, ERR)

    int32 retc = swe_helio_cross_ut(ipl, x2cross, jd_ut, iflag, dir, jd_cross, serr);

    DBL_PUT(jdCrossArray, jd_cross)
    ERR_BUILDER_APPEND_IF_SERR
    return retc;
}

/*
 * ============================================================================
 * Normalisation, rounding and formatting helpers (swephlib.c).
 * A `centisec` is an int32 holding 1/100 of an arc second (or of a second of
 * time), so all of these map onto Java int.
 * ============================================================================
 */

/*
 * centisec swe_csnorm(centisec p)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_csnorm
 * Signature: (I)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1csnorm(JNIEnv *env, jclass swephexp, jint p) {
    return swe_csnorm(p);
}

/*
 * centisec swe_difcsn(centisec p1, centisec p2)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_difcsn
 * Signature: (II)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1difcsn(JNIEnv *env, jclass swephexp, jint p1, jint p2) {
    return swe_difcsn(p1, p2);
}

/*
 * double swe_difdegn(double p1, double p2)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_difdegn
 * Signature: (DD)D
 */
JNIEXPORT jdouble JNICALL
Java_swisseph_SwephExp_swe_1difdegn(JNIEnv *env, jclass swephexp, jdouble p1, jdouble p2) {
    return swe_difdegn(p1, p2);
}

/*
 * centisec swe_difcs2n(centisec p1, centisec p2)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_difcs2n
 * Signature: (II)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1difcs2n(JNIEnv *env, jclass swephexp, jint p1, jint p2) {
    return swe_difcs2n(p1, p2);
}

/*
 * double swe_difdeg2n(double p1, double p2)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_difdeg2n
 * Signature: (DD)D
 */
JNIEXPORT jdouble JNICALL
Java_swisseph_SwephExp_swe_1difdeg2n(JNIEnv *env, jclass swephexp, jdouble p1, jdouble p2) {
    return swe_difdeg2n(p1, p2);
}

/*
 * double swe_difrad2n(double p1, double p2)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_difrad2n
 * Signature: (DD)D
 */
JNIEXPORT jdouble JNICALL
Java_swisseph_SwephExp_swe_1difrad2n(JNIEnv *env, jclass swephexp, jdouble p1, jdouble p2) {
    return swe_difrad2n(p1, p2);
}

/*
 * centisec swe_csroundsec(centisec x)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_csroundsec
 * Signature: (I)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1csroundsec(JNIEnv *env, jclass swephexp, jint x) {
    return swe_csroundsec(x);
}

/*
 * int32 swe_d2l(double x)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_d2l
 * Signature: (D)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1d2l(JNIEnv *env, jclass swephexp, jdouble x) {
    return swe_d2l(x);
}

/*
 * int swe_day_of_week(double jd)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_day_of_week
 * Signature: (D)I
 */
JNIEXPORT jint JNICALL
Java_swisseph_SwephExp_swe_1day_1of_1week(JNIEnv *env, jclass swephexp, jdouble jd) {
    return swe_day_of_week(jd);
}

/*
 * char *swe_cs2timestr(CSEC t, int sep, AS_BOOL suppressZero, char *a)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_cs2timestr
 * Signature: (ICZ)Ljava/lang/String;
 */
JNIEXPORT jstring JNICALL
Java_swisseph_SwephExp_swe_1cs2timestr(JNIEnv *env, jclass swephexp, jint t,
                                       jchar sep, jboolean suppressZero) {
    char a[AS_MAXCH];
    *a = '\0';
    const char *str = swe_cs2timestr(t, (int) sep, JNI_TRUE == suppressZero, a);
    return newJString(env, NULL != str ? str : a);
}

/*
 * char *swe_cs2lonlatstr(CSEC t, char pchar, char mchar, char *s)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_cs2lonlatstr
 * Signature: (ICC)Ljava/lang/String;
 */
JNIEXPORT jstring JNICALL
Java_swisseph_SwephExp_swe_1cs2lonlatstr(JNIEnv *env, jclass swephexp, jint t,
                                         jchar pchar, jchar mchar) {
    char s[AS_MAXCH];
    *s = '\0';
    const char *str = swe_cs2lonlatstr(t, (char) pchar, (char) mchar, s);
    return newJString(env, NULL != str ? str : s);
}

/*
 * char *swe_cs2degstr(CSEC t, char *a)
 *
 * Class:     swisseph_SwephExp
 * Method:    swe_cs2degstr
 * Signature: (I)Ljava/lang/String;
 */
JNIEXPORT jstring JNICALL
Java_swisseph_SwephExp_swe_1cs2degstr(JNIEnv *env, jclass swephexp, jint t) {
    char a[AS_MAXCH];
    *a = '\0';
    const char *str = swe_cs2degstr(t, a);
    return newJString(env, NULL != str ? str : a);
}
