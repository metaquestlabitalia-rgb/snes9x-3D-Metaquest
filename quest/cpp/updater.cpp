#include "updater.h"
#include "log.h"

#include <android_native_app_glue.h>
#include <jni.h>

#ifndef APP_VERSION_CODE
#define APP_VERSION_CODE 1
#endif
#ifndef APP_RELEASE_TAG
#define APP_RELEASE_TAG "megadrive-3d-latest"
#endif
#ifndef APP_APK_NAME
#define APP_APK_NAME "MegaDrive-3D.apk"
#endif

namespace updater {
namespace {

constexpr const char *kReleases =
	"https://github.com/metaquestlabitalia-rgb/snes9x-3D-Metaquest/releases";

std::string VersionUrl()
{
	return std::string(kReleases) + "/download/" APP_RELEASE_TAG "/version.txt";
}

std::string ApkUrl()
{
	return std::string(kReleases) + "/download/" APP_RELEASE_TAG "/" APP_APK_NAME;
}

std::string PageUrl()
{
	return std::string(kReleases) + "/tag/" APP_RELEASE_TAG;
}

JNIEnv *Env(android_app *app)
{
	JNIEnv *env = nullptr;
	if (app->activity->vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6) != JNI_OK)
		app->activity->vm->AttachCurrentThread(&env, nullptr);
	return env;
}

// The app's own classes are only reachable through the activity's class
// loader; FindClass on this thread sees just the system ones.
jclass g_class = nullptr;

jclass UpdaterClass(android_app *app, JNIEnv *env)
{
	if (g_class)
		return g_class;

	jclass activity_class = env->GetObjectClass(app->activity->clazz);
	jmethodID get_loader = env->GetMethodID(activity_class, "getClassLoader",
	                                        "()Ljava/lang/ClassLoader;");
	jobject loader = env->CallObjectMethod(app->activity->clazz, get_loader);
	jclass loader_class = env->FindClass("java/lang/ClassLoader");
	jmethodID load = env->GetMethodID(loader_class, "loadClass",
	                                  "(Ljava/lang/String;)Ljava/lang/Class;");
	jstring name = env->NewStringUTF("com.retro16vr.Updater");
	jobject found = env->CallObjectMethod(loader, load, name);
	if (env->ExceptionCheck())
	{
		env->ExceptionClear();
		LOGW("updater: class not found");
		found = nullptr;
	}
	if (found)
		g_class = static_cast<jclass>(env->NewGlobalRef(found));

	env->DeleteLocalRef(name);
	env->DeleteLocalRef(loader);
	env->DeleteLocalRef(loader_class);
	env->DeleteLocalRef(activity_class);
	if (found)
		env->DeleteLocalRef(found);
	return g_class;
}

int StaticInt(android_app *app, const char *field)
{
	JNIEnv *env = Env(app);
	jclass cls = env ? UpdaterClass(app, env) : nullptr;
	if (!cls)
		return -1;
	jfieldID id = env->GetStaticFieldID(cls, field, "I");
	return id ? env->GetStaticIntField(cls, id) : -1;
}

void CallStatic(android_app *app, const char *method, const char *signature,
                bool with_activity, const std::string &url, bool with_version)
{
	JNIEnv *env = Env(app);
	jclass cls = env ? UpdaterClass(app, env) : nullptr;
	if (!cls)
		return;
	jmethodID id = env->GetStaticMethodID(cls, method, signature);
	if (!id)
	{
		env->ExceptionClear();
		return;
	}
	jstring text = env->NewStringUTF(url.c_str());
	if (with_activity)
		env->CallStaticVoidMethod(cls, id, app->activity->clazz, text);
	else if (with_version)
		env->CallStaticVoidMethod(cls, id, text, static_cast<jint>(APP_VERSION_CODE));
	if (env->ExceptionCheck())
	{
		env->ExceptionDescribe();
		env->ExceptionClear();
	}
	env->DeleteLocalRef(text);
}

} // namespace

void Check(android_app *app)
{
	LOGI("updater: this is build %d, checking %s", APP_VERSION_CODE, VersionUrl().c_str());
	CallStatic(app, "check", "(Ljava/lang/String;I)V", false, VersionUrl(), true);
}

void Install(android_app *app)
{
	CallStatic(app, "install", "(Landroid/app/Activity;Ljava/lang/String;)V", true, ApkUrl(),
	           false);
}

void OpenDownloadPage(android_app *app)
{
	CallStatic(app, "openPage", "(Landroid/app/Activity;Ljava/lang/String;)V", true, PageUrl(),
	           false);
}

State GetState(android_app *app)
{
	const int value = StaticInt(app, "state");
	if (value < 0 || value > static_cast<int>(State::NeedsPermission))
		return State::Idle;
	return static_cast<State>(value);
}

int Latest(android_app *app) { return StaticInt(app, "latest"); }
int Progress(android_app *app) { return StaticInt(app, "progress"); }
int Current() { return APP_VERSION_CODE; }

} // namespace updater
