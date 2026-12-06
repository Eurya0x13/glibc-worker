/* Return kind, normalized parameter kinds, and the corresponding C ABI.
   Every JNI reference, including arrays, uses the L kind. */
GW_TYPED_NATIVE(I_0, 'I', "", jint, i, (JNIEnv *, jobject), (env, a[0].l))
GW_TYPED_NATIVE(J_0, 'J', "", jlong, j, (JNIEnv *, jobject), (env, a[0].l))
GW_TYPED_NATIVE(Z_0, 'Z', "", jboolean, z, (JNIEnv *, jobject), (env, a[0].l))
GW_TYPED_NATIVE(I_I, 'I', "I", jint, i, (JNIEnv *, jobject, jint),
                (env, a[0].l, a[1].i))
GW_TYPED_NATIVE(I_J, 'I', "J", jint, i, (JNIEnv *, jobject, jlong),
                (env, a[0].l, a[1].j))
GW_TYPED_NATIVE(J_J, 'J', "J", jlong, j, (JNIEnv *, jobject, jlong),
                (env, a[0].l, a[1].j))
GW_TYPED_NATIVE(I_L, 'I', "L", jint, i, (JNIEnv *, jobject, jobject),
                (env, a[0].l, a[1].l))
GW_TYPED_NATIVE(I_JI, 'I', "JI", jint, i, (JNIEnv *, jobject, jlong, jint),
                (env, a[0].l, a[1].j, a[2].i))
GW_TYPED_NATIVE(J_JI, 'J', "JI", jlong, j, (JNIEnv *, jobject, jlong, jint),
                (env, a[0].l, a[1].j, a[2].i))
GW_TYPED_NATIVE(L_JI, 'L', "JI", jobject, l, (JNIEnv *, jobject, jlong, jint),
                (env, a[0].l, a[1].j, a[2].i))
GW_TYPED_NATIVE(L_LL, 'L', "LL", jobject, l,
                (JNIEnv *, jobject, jobject, jobject),
                (env, a[0].l, a[1].l, a[2].l))
GW_TYPED_NATIVE(I_JII, 'I', "JII", jint, i,
                (JNIEnv *, jobject, jlong, jint, jint),
                (env, a[0].l, a[1].j, a[2].i, a[3].i))
GW_TYPED_NATIVE(I_JLI, 'I', "JLI", jint, i,
                (JNIEnv *, jobject, jlong, jobject, jint),
                (env, a[0].l, a[1].j, a[2].l, a[3].i))
GW_TYPED_NATIVE(I_JLILI, 'I', "JLILI", jint, i,
                (JNIEnv *, jobject, jlong, jobject, jint, jobject, jint),
                (env, a[0].l, a[1].j, a[2].l, a[3].i, a[4].l, a[5].i))
