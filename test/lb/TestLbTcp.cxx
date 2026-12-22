// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

/*
 * Run cm4all-beng-lb with a "tcp" pool whose backend closes the
 * connection while the client is still receiving the response.
 */

#include "memory/fb_pool.hxx" // for FB_SIZE
#include "lib/openssl/Ctx.hxx"
#include "lib/openssl/Dummy.hxx"
#include "lib/openssl/Error.hxx"
#include "lib/openssl/Key.hxx"
#include "lib/openssl/MemBio.hxx"
#include "lib/openssl/UniqueSSL.hxx"
#include "io/UniqueFileDescriptor.hxx"
#include "io/linux/MemFD.hxx"
#include "net/AllocatedSocketAddress.hxx"
#include "net/SocketError.hxx"
#include "net/UniqueSocketDescriptor.hxx"
#include "system/Error.hxx"
#include "util/SpanCast.hxx"

#include <fmt/format.h>
#include <gtest/gtest.h>

#include <openssl/pem.h>

#include <array>
#include <chrono>
#include <thread>

#include <linux/sockios.h> // for SIOCOUTQ
#include <signal.h>
#include <stdlib.h> // for _exit()
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <unistd.h>

using std::string_view_literals::operator""sv;

namespace {

class LbProcess {
	pid_t pid;

public:
	explicit LbProcess(const char *config_file) {
		pid = fork();
		if (pid < 0)
			throw MakeErrno("fork() failed");

		if (pid == 0) {
			execl("./cm4all-beng-lb", "cm4all-beng-lb",
			      "--config-file", config_file,
			      nullptr);
			fmt::print(stderr, "exec failed: {}\n", strerror(errno));
			_exit(EXIT_FAILURE);
		}
	}

	~LbProcess() noexcept {
		kill(pid, SIGKILL);
		waitpid(pid, nullptr, 0);
	}

	LbProcess(const LbProcess &) = delete;
	LbProcess &operator=(const LbProcess &) = delete;

	bool IsAlive() const noexcept {
		siginfo_t info{};
		return waitid(P_PID, pid, &info, WEXITED|WNOHANG|WNOWAIT) == 0 &&
			info.si_pid == 0;
	}
};

static void
SetTimeouts(SocketDescriptor s)
{
	static constexpr struct timeval timeout{.tv_sec = 10};
	if (!s.SetOption(SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) ||
	    !s.SetOption(SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)))
		throw MakeSocketError("setsockopt() failed");
}

class Client {
	UniqueSocketDescriptor fd;
	UniqueSSL ssl;

public:
	Client(SocketAddress address, SSL_CTX *ssl_ctx) {
		/* retry until beng-lb has started listening */
		for (unsigned i = 0;; ++i) {
			if (!fd.Create(AF_LOCAL, SOCK_STREAM, 0))
				throw MakeSocketError("socket() failed");

			if (fd.Connect(address))
				break;

			if (i >= 100)
				throw MakeSocketError("connect() failed");

			fd.Close();
			std::this_thread::sleep_for(std::chrono::milliseconds{50});
		}

		SetTimeouts(fd);

		if (ssl_ctx != nullptr) {
			ssl.reset(SSL_new(ssl_ctx));
			SSL_set_fd(ssl.get(), fd.Get());
			if (SSL_connect(ssl.get()) != 1)
				throw SslError("SSL_connect() failed");
		}
	}

	SocketDescriptor GetSocket() const noexcept {
		return fd;
	}

	ssize_t Send(std::span<const std::byte> src) noexcept {
		if (ssl)
			return SSL_write(ssl.get(), src.data(), src.size());

		return fd.Send(src);
	}

	ssize_t Receive(std::span<std::byte> dest) noexcept {
		if (ssl)
			return SSL_read(ssl.get(), dest.data(), dest.size());

		return fd.Receive(dest);
	}
};

static constexpr std::byte
MakeByte(std::size_t position) noexcept
{
	return static_cast<std::byte>(position % 251);
}

/**
 * Wait until the peer has received everything we sent.
 */
static bool
WaitConsumed(SocketDescriptor s)
{
	for (unsigned i = 0; i < 200; ++i) {
		int outq;
		if (ioctl(s.Get(), SIOCOUTQ, &outq) < 0)
			throw MakeErrno("ioctl(SIOCOUTQ) failed");

		if (outq == 0)
			return true;

		std::this_thread::sleep_for(std::chrono::milliseconds{1});
	}

	return false;
}

/**
 * Send data in small chunks until beng-lb stops receiving it.
 *
 * @return the number of bytes beng-lb has received
 */
static std::size_t
Feed(SocketDescriptor backend, std::size_t limit)
{
	std::size_t position = 0;
	while (position < limit) {
		std::array<std::byte, 1024> buffer;
		for (std::size_t i = 0; i < buffer.size(); ++i)
			buffer[i] = MakeByte(position + i);

		if (backend.Send(buffer) != static_cast<ssize_t>(buffer.size()))
			throw MakeSocketError("send() failed");

		if (!WaitConsumed(backend))
			break;

		position += buffer.size();
	}

	return position;
}

static UniqueFileDescriptor
CreateMemFD(std::string_view contents)
{
	return ::CreateMemFD("beng-lb-test", AsBytes(contents));
}

static std::string
GetFdPath(FileDescriptor fd) noexcept
{
	/* the file descriptor is not inherited (O_CLOEXEC), but
	   beng-lb can open it through our /proc directory */
	return fmt::format("/proc/{}/fd/{}"sv, getpid(), fd.Get());
}

static void
TestBackendClosed(const bool tls)
{
	/* the client may send to a crashed beng-lb */
	signal(SIGPIPE, SIG_IGN);

	const auto backend_path = fmt::format("@beng-lb-test-{}-{}-backend"sv,
					      getpid(), tls);
	const auto frontend_path = fmt::format("@beng-lb-test-{}-{}-frontend"sv,
					       getpid(), tls);

	AllocatedSocketAddress backend_address, frontend_address;
	backend_address.SetLocal(backend_path.c_str());
	frontend_address.SetLocal(frontend_path.c_str());

	UniqueSocketDescriptor backend_listener;
	if (!backend_listener.Create(AF_LOCAL, SOCK_STREAM, 0) ||
	    !backend_listener.Bind(backend_address) ||
	    !backend_listener.Listen(4))
		throw MakeSocketError("Failed to create backend listener");
	SetTimeouts(backend_listener);

	std::string ssl_config;
	UniqueFileDescriptor cert_fd, key_fd;
	SslCtx ssl_ctx;
	if (tls) {
		const auto key = GenerateEcKey();
		const auto cert = MakeSelfSignedDummyCert(*key, "localhost"sv);

		cert_fd = CreateMemFD(BioWriterToString([&cert](BIO &bio){
			PEM_write_bio_X509(&bio, cert.get());
		}));

		key_fd = CreateMemFD(BioWriterToString([&key](BIO &bio){
			PEM_write_bio_PrivateKey(&bio, key.get(), nullptr,
						 nullptr, 0, nullptr, nullptr);
		}));

		ssl_config = fmt::format("  ssl \"yes\"\n"
					 "  ssl_cert \"{}\" \"{}\"\n"sv,
					 GetFdPath(cert_fd), GetFdPath(key_fd));

		ssl_ctx = SslCtx{TLS_client_method()};
	}

	const auto config_fd = CreateMemFD(fmt::format(R"(
pool "backend" {{
  protocol "tcp"
  member "{}"
}}

listener "frontend" {{
  bind "{}"
  pool "backend"
{}}}
)"sv, backend_path, frontend_path, ssl_config));

	const LbProcess lb{GetFdPath(config_fd).c_str()};

	/* measure how much data beng-lb accepts from the backend
	   while the client doesn't receive anything */
	std::size_t capacity;
	{
		Client client{frontend_address, ssl_ctx.get()};
		auto backend = backend_listener.Accept();
		ASSERT_TRUE(backend.IsDefined());

		capacity = Feed(backend, SIZE_MAX);
	}

	/* send less, so beng-lb receives everything (and the
	   backend's EOF), but still has data in its input buffer
	   which cannot be sent to the client */
	const std::size_t size = capacity - FB_SIZE / 2;

	Client client{frontend_address, ssl_ctx.get()};
	auto backend = backend_listener.Accept();
	ASSERT_TRUE(backend.IsDefined());
	SetTimeouts(backend);

	ASSERT_EQ(Feed(backend, size), size);

	if (!tls) {
		int n;
		ASSERT_EQ(ioctl(client.GetSocket().Get(), FIONREAD, &n), 0);
		ASSERT_LT(static_cast<std::size_t>(n), size);
	}

	/* the backend closes the connection; wait until beng-lb has
	   closed its outbound socket */
	backend.ShutdownWrite();

	std::array<std::byte, 16384> buffer;
	ASSERT_EQ(backend.Receive(buffer), 0);

	/* now the client sends something; beng-lb must not attempt
	   to forward this to the closed outbound socket */
	ASSERT_GT(client.Send(AsBytes("hello"sv)), 0);

	/* receive the complete response */
	std::size_t position = 0;
	while (true) {
		const auto nbytes = client.Receive(buffer);
		if (nbytes <= 0)
			break;

		for (std::size_t i = 0; i < static_cast<std::size_t>(nbytes); ++i)
			ASSERT_EQ(buffer[i], MakeByte(position + i));
		position += nbytes;
	}

	EXPECT_EQ(position, size);
	EXPECT_TRUE(lb.IsAlive());
}

} // anonymous namespace

TEST(LbTcp, BackendClosed)
{
	TestBackendClosed(false);
}

TEST(LbTcp, BackendClosedTls)
{
	TestBackendClosed(true);
}
