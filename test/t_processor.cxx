// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#include "TestInstance.hxx"
#include "RecordingStringSinkHandler.hxx"
#include "http/rl/FailingResourceLoader.hxx"
#include "translation/FailingService.hxx"
#include "bp/XmlProcessor.hxx"
#include "bp/WidgetLookupProcessor.hxx"
#include "widget/Inline.hxx"
#include "widget/Widget.hxx"
#include "widget/Registry.hxx"
#include "strmap.hxx"
#include "widget/Ptr.hxx"
#include "widget/Class.hxx"
#include "widget/View.hxx"
#include "widget/Context.hxx"
#include "widget/LookupHandler.hxx"
#include "widget/RewriteUri.hxx"
#include "istream/istream.hxx"
#include "istream/BlockIstream.hxx"
#include "istream/StringSink.hxx"
#include "istream/istream_string.hxx"
#include "uri/Extract.hxx"
#include "pool/pool.hxx"
#include "pool/SharedPtr.hxx"
#include "util/Cancellable.hxx"
#include "util/PrintException.hxx"
#include "stopwatch.hxx"

#include <gtest/gtest.h>

#include <string>

#include <stdlib.h>
#include <stdio.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>

using std::string_view_literals::operator""sv;

/*
 * emulate missing libraries
 *
 */

/**
 * The headers of the widget which was embedded last.
 */
static const StringMap *last_widget_headers;

UnusedIstreamPtr
embed_inline_widget(struct pool &pool,
		    SharedPoolPtr<WidgetContext>,
		    const StopwatchPtr &,
		    [[maybe_unused]] bool plain_text,
		    Widget &widget) noexcept
{
	last_widget_headers = widget.from_template.headers;

	const char *s = widget.GetIdPath();
	if (s == nullptr)
		s = "widget";

	return istream_string_new(pool, s);
}

RewriteUriMode
parse_uri_mode(std::string_view s) noexcept
{
	return s == "response"sv
		? RewriteUriMode::RESPONSE
		: RewriteUriMode::DIRECT;
}

static constexpr auto rewritten_uri = "REWRITTEN"sv;

static unsigned n_rewrite_widget_uri;

UnusedIstreamPtr
rewrite_widget_uri(struct pool &pool,
		   SharedPoolPtr<WidgetContext> , const StopwatchPtr &,
		   [[maybe_unused]] Widget &widget,
		   std::string_view value,
		   [[maybe_unused]] RewriteUriMode mode,
		   [[maybe_unused]] bool stateful,
		   [[maybe_unused]] const char *view,
		   [[maybe_unused]] const struct escape_class *escape) noexcept
{
	++n_rewrite_widget_uri;

	if (UriHasAuthority(value))
		/* like the real implementation */
		return nullptr;

	return istream_string_new(pool, rewritten_uri);
}

/*
 * WidgetLookupHandler
 *
 */

class MyWidgetLookupHandler final : public WidgetLookupHandler {
public:
	/* virtual methods from class WidgetLookupHandler */
	void WidgetFound([[maybe_unused]] Widget &widget) noexcept override {
		fprintf(stderr, "widget found\n");
	}

	void WidgetNotFound() noexcept override {
		fprintf(stderr, "widget not found\n");
	}

	void WidgetLookupError(std::exception_ptr ep) noexcept override {
		PrintException(ep);
	}
};

/*
 * tests
 *
 */

TEST(Processor, Abort)
{
	TestInstance instance;

	auto pool = pool_new_libc(instance.root_pool, "test");

	FailingTranslationService translation_service;
	FailingResourceLoader resource_loader;

	auto ctx = SharedPoolPtr<WidgetContext>::Make
		(*pool, instance.event_loop,
		 nullptr,
		 translation_service,
		 resource_loader, resource_loader,
		 nullptr,
		 nullptr, nullptr,
		 "localhost:8080",
		 "localhost:8080",
		 "/beng.html",
		 "http://localhost:8080/beng.html",
		 "/beng.html"sv,
		 nullptr,
		 nullptr, nullptr, SessionId{}, nullptr,
		 nullptr);
	auto &widget = ctx->AddRootWidget(MakeRootWidget(instance.root_pool,
							 nullptr));

	CancellablePointer cancel_ptr;
	MyWidgetLookupHandler handler;
	processor_lookup_widget(*pool, nullptr, istream_block_new(*pool),
				widget, "foo", std::move(ctx),
				PROCESSOR_CONTAINER,
				handler, cancel_ptr);

	cancel_ptr.Cancel();

	pool.reset();
}

/**
 * Run the XML processor on the given template and return its output.
 *
 * The container widget is a child of the root widget (unless #root is
 * true), because rewriting URIs and prefixing XML ids both require a
 * widget which is not the root.
 */
static std::string
Process(std::string_view html, unsigned options, bool root=false)
{
	TestInstance instance;

	auto pool = pool_new_libc(instance.root_pool, "test");

	FailingTranslationService translation_service;
	FailingResourceLoader resource_loader;

	/* a widget registry is needed only to make the parser
	   recognize <c:widget>; our embed_inline_widget() stub never
	   looks up a class */
	WidgetRegistry widget_registry{instance.root_pool, translation_service};

	auto ctx = SharedPoolPtr<WidgetContext>::Make
		(*pool, instance.event_loop,
		 nullptr,
		 translation_service,
		 resource_loader, resource_loader,
		 &widget_registry,
		 nullptr, nullptr,
		 "localhost:8080",
		 "localhost:8080",
		 "/beng.html",
		 "http://localhost:8080/beng.html",
		 "/beng.html"sv,
		 nullptr,
		 nullptr, nullptr, SessionId{}, nullptr,
		 nullptr);
	auto &root_widget = ctx->AddRootWidget(MakeRootWidget(instance.root_pool,
							      nullptr));

	static WidgetView view{nullptr};
	static WidgetClass cls;

	auto container = MakeWidget(instance.root_pool, nullptr);
	container->parent = &root_widget;
	container->SetId("foo"sv);
	container->SetClassName("bar"sv);
	container->cls = &cls;
	container->from_template.view = container->from_request.view = &view;
	root_widget.children.push_front(*container.release());

	RecordingStringSinkHandler handler;
	auto &sink =
		NewStringSink(*pool,
			      processor_process(*pool, nullptr,
						istream_string_new(*pool, html),
						root ? root_widget : root_widget.children.front(),
						std::move(ctx), options),
			      handler, handler.cancel_ptr);
	ReadStringSink(sink);

	instance.event_loop.Run();

	auto result = std::move(handler).TakeValue();
	pool.reset();
	return result;
}

static constexpr unsigned rewrite_and_prefix_options =
	PROCESSOR_REWRITE_URL|PROCESSOR_FOCUS_WIDGET|PROCESSOR_PREFIX_XML_ID;

/**
 * An "id" attribute before the URI attribute is prefixed (control
 * group for AnchorNameAfterHref).
 */
TEST(Processor, AnchorNameBeforeHref)
{
	EXPECT_EQ(Process(R"(<a name="___y" href="/x">z</a>)"sv,
			  rewrite_and_prefix_options),
		  R"(<a name="C_foo__y" href="REWRITTEN">z</a>)"sv);
}

/**
 * The "name" attribute of an anchor which follows the "href"
 * attribute must not be edited: its substitution would be added to
 * the #ReplaceIstream before the (postponed) "href" substitution,
 * which is out of order, and used to make #ReplaceIstream loop
 * forever.
 */
TEST(Processor, AnchorNameAfterHref)
{
	EXPECT_EQ(Process(R"(<a href="/x" name="___y">z</a>)"sv,
			  rewrite_and_prefix_options),
		  R"(<a href="REWRITTEN" name="___y">z</a>)"sv);
}

static constexpr unsigned style_options =
	PROCESSOR_REWRITE_URL|PROCESSOR_STYLE|
	PROCESSOR_PREFIX_CSS_CLASS|PROCESSOR_PREFIX_XML_ID;

/**
 * A "style" attribute with a URI which cannot be rewritten (absolute
 * URI) must be left alone, and must not leak anything.
 */
TEST(Processor, StyleNotRewritten)
{
	static constexpr auto html =
		R"html(<p style="background: url('http://example.com/a.png')">x</p>)html"sv;

	EXPECT_EQ(Process(html, style_options), html);
}

/**
 * URIs in "style" attributes of the root widget are never rewritten;
 * rewrite_widget_uri() must not even be called.
 */
TEST(Processor, StyleRoot)
{
	static constexpr auto html =
		R"html(<p style="background: url('a.png')">x</p>)html"sv;

	n_rewrite_widget_uri = 0;
	EXPECT_EQ(Process(html, style_options, true), html);
	EXPECT_EQ(n_rewrite_widget_uri, 0U);
}

/**
 * Control group: a relative URI in a "style" attribute is rewritten.
 */
TEST(Processor, StyleRewritten)
{
	EXPECT_EQ(Process(R"html(<p style="background: url('a.png')">x</p>)html"sv,
			  style_options),
		  R"html(<p style="background: url('REWRITTEN')">x</p>)html"sv);
}

/**
 * Embed a widget which sets one request header, and return whether
 * that header was accepted.
 */
static bool
WidgetHeaderAccepted(const char *name)
{
	const std::string html = std::string{R"(<c:widget type="foo"><c:header name=")"} +
		name + R"(" value="bar"/></c:widget>)";

	last_widget_headers = nullptr;
	Process(html, PROCESSOR_CONTAINER);

	return last_widget_headers != nullptr &&
		!last_widget_headers->IsEmpty();
}

TEST(Processor, WidgetHeaderAllowed)
{
	for (const char *name : {"X-Foo", "x-foo", "X-FOO",
				 /* still allowed because at least one
				    widget relies on it */
				 "X-CM4all-View", "x-cm4all-view",
				 "X-CM4ALL-VIEW"})
		EXPECT_TRUE(WidgetHeaderAccepted(name)) << name;
}

/**
 * Header names which beng-proxy generates itself must be rejected,
 * no matter how they are spelled.
 */
TEST(Processor, WidgetHeaderReserved)
{
	for (const char *name : {"x-cm4all-althost", "X-CM4all-AltHost",
				 "x-cm4all-chain", "X-CM4all-Chain",
				 "x-cm4all-csrf-token", "X-CM4all-CSRF-Token",
				 "x-cm4all-host", "X-CM4all-Host",
				 "x-cm4all-https", "X-CM4all-HTTPS",
				 "x-cm4all-docroot", "X-CM4all-DocRoot",
				 "x-cm4all-beng-user", "X-CM4all-BENG-User",
				 "x-cm4all-widget-foo", "X-CM4all-Widget-Foo",
				 "x-forwarded-for", "X-Forwarded-For",
				 /* not "X-" at all */
				 "Host", "host"})
		EXPECT_FALSE(WidgetHeaderAccepted(name)) << name;
}

/**
 * c:mode=response must not request the response of the widget being
 * processed (infinite recursion).
 */
TEST(Processor, ResponseModeSelf)
{
	static constexpr auto html =
		R"(<a c:base="widget" c:mode="response" href="/x">z</a>)"sv;

	n_rewrite_widget_uri = 0;
	EXPECT_EQ(Process(html, PROCESSOR_REWRITE_URL),
		  R"(<a   href="/x">z</a>)"sv);
	EXPECT_EQ(n_rewrite_widget_uri, 0U);
}

/**
 * Control group: c:mode=response for a child widget is allowed.
 */
TEST(Processor, ResponseModeChild)
{
	static constexpr auto html =
		R"(<c:widget id="x" type="foo"/><a c:base="child" c:mode="response" href="x/">z</a>)"sv;

	n_rewrite_widget_uri = 0;
	EXPECT_EQ(Process(html, PROCESSOR_REWRITE_URL|PROCESSOR_CONTAINER),
		  R"(foo:x<a   href="REWRITTEN">z</a>)"sv);
	EXPECT_EQ(n_rewrite_widget_uri, 1U);
}
