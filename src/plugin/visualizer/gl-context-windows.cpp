#include "plugin/visualizer/gl-context.hpp"

#include <GL/glew.h>

#include <windows.h>

namespace pm::viz {

namespace {

// WGL_ARB_create_context(_profile)
constexpr int kContextMajorVersion = 0x2091;
constexpr int kContextMinorVersion = 0x2092;
constexpr int kContextFlags = 0x2094;
constexpr int kContextProfileMask = 0x9126;
constexpr int kContextCoreProfileBit = 0x0001;
constexpr int kContextForwardCompatibleBit = 0x0002;
using CreateContextAttribs = HGLRC(WINAPI *)(HDC, HGLRC, const int *);

constexpr wchar_t kWindowClass[] = L"obs-vj-gl";

class WglContext : public GlContext {
public:
	~WglContext() override
	{
		if (context_) {
			if (wglGetCurrentContext() == context_) {
				wglMakeCurrent(nullptr, nullptr);
			}
			wglDeleteContext(context_);
		}
		if (window_) {
			if (dc_) {
				ReleaseDC(window_, dc_);
			}
			DestroyWindow(window_);
		}
	}

	bool init(std::string &error)
	{
		HINSTANCE instance = GetModuleHandleW(nullptr);
		WNDCLASSW wc = {};
		wc.style = CS_OWNDC;
		wc.lpfnWndProc = DefWindowProcW;
		wc.hInstance = instance;
		wc.lpszClassName = kWindowClass;
		RegisterClassW(&wc); // fails harmlessly when registered already

		// A hidden top-level window (a message-only one hangs context
		// creation on some drivers). Its thread must call pumpMessages()
		// regularly: a window that doesn't answer hangs anyone broadcasting
		// to every window (SendMessage(HWND_BROADCAST, ...)).
		window_ = CreateWindowExW(0, kWindowClass, L"", WS_POPUP, 0, 0, 16, 16, nullptr, nullptr, instance,
					  nullptr);
		if (!window_) {
			error = "CreateWindow failed";
			return false;
		}
		dc_ = GetDC(window_);
		PIXELFORMATDESCRIPTOR pfd = {};
		pfd.nSize = sizeof pfd;
		pfd.nVersion = 1;
		pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
		pfd.iPixelType = PFD_TYPE_RGBA;
		pfd.cColorBits = 32;
		pfd.cAlphaBits = 8;
		pfd.cDepthBits = 24;
		pfd.iLayerType = PFD_MAIN_PLANE;
		const int format = ChoosePixelFormat(dc_, &pfd);
		if (!format || !SetPixelFormat(dc_, format, &pfd)) {
			error = "no OpenGL pixel format";
			return false;
		}

		// A legacy context first, to get wglCreateContextAttribsARB.
		HGLRC legacy = wglCreateContext(dc_);
		if (!legacy || !wglMakeCurrent(dc_, legacy)) {
			if (legacy) {
				wglDeleteContext(legacy);
			}
			error = "wglCreateContext failed (no OpenGL driver?)";
			return false;
		}
		auto createAttribs =
			reinterpret_cast<CreateContextAttribs>(wglGetProcAddress("wglCreateContextAttribsARB"));
		if (createAttribs) {
			const int attribs[] = {kContextMajorVersion,
					       3,
					       kContextMinorVersion,
					       3,
					       kContextProfileMask,
					       kContextCoreProfileBit,
					       kContextFlags,
					       kContextForwardCompatibleBit,
					       0};
			context_ = createAttribs(dc_, nullptr, attribs);
		}
		wglMakeCurrent(nullptr, nullptr);
		wglDeleteContext(legacy);
		if (!context_) {
			error = "OpenGL 3.3 core is not available";
			return false;
		}
		if (!makeCurrent()) {
			error = "wglMakeCurrent failed";
			return false;
		}

		glewExperimental = GL_TRUE;
		const GLenum glew = glewInit();
		// glewInit asks for extensions the old way, which a core context
		// reports as an error: clear it.
		while (glGetError() != GL_NO_ERROR) {
		}
		if (glew != GLEW_OK) {
			error = "glewInit failed: ";
			error += reinterpret_cast<const char *>(glewGetErrorString(glew));
			return false;
		}
		return true;
	}

	bool makeCurrent() override { return wglMakeCurrent(dc_, context_) == TRUE; }
	void doneCurrent() override { wglMakeCurrent(nullptr, nullptr); }

private:
	HWND window_ = nullptr;
	HDC dc_ = nullptr;
	HGLRC context_ = nullptr;
};

} // namespace

std::unique_ptr<GlContext> GlContext::create(std::string &error)
{
	auto context = std::make_unique<WglContext>();
	if (!context->init(error)) {
		return nullptr;
	}
	return context;
}

void GlContext::pumpMessages()
{
	MSG msg;
	while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}
}

std::string GlContext::describeCurrent()
{
	auto text = [](GLenum name) {
		const auto *s = reinterpret_cast<const char *>(glGetString(name));
		return std::string(s ? s : "?");
	};
	return text(GL_VENDOR) + " / " + text(GL_RENDERER) + " / " + text(GL_VERSION);
}

} // namespace pm::viz
