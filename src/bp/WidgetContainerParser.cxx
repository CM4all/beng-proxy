// SPDX-License-Identifier: BSD-2-Clause
// Copyright CM4all GmbH
// author: Max Kellermann <max.kellermann@ionos.com>

#include "WidgetContainerParser.hxx"
#include "widget/Context.hxx"
#include "widget/Widget.hxx"
#include "pool/pool.hxx"
#include "pool/tpool.hxx"
#include "http/HeaderValue.hxx"
#include "uri/Escape.hxx"
#include "uri/PRelative.hxx"
#include "util/CharUtil.hxx"
#include "util/StringCompare.hxx"
#include "util/StringVerify.hxx"
#include "escape/Class.hxx"
#include "escape/HTML.hxx"
#include "escape/Pool.hxx"
#include "AllocatorPtr.hxx"
#include "strmap.hxx"

#include <stdexcept>

using std::string_view_literals::operator""sv;

WidgetContainerParser::WidgetContainerParser(struct pool &_pool,
					     Widget &_container,
					     SharedPoolPtr<WidgetContext> &&_ctx) noexcept
	:container(_container), ctx(std::move(_ctx)),
	 widget(container.pool, _pool) {}

inline void
WidgetContainerParser::CancelWidget() noexcept
{
	assert(tag == Tag::WIDGET);
	assert(widget.widget != nullptr);

	widget.widget.reset();
	tag = Tag::IGNORE;
}

inline bool
WidgetContainerParser::OnStartElementInWidget(XmlParserTagType type,
					      std::string_view name) noexcept
{
	SkipPrefix(name, "c:"sv);

	if (name == "widget"sv) {
		if (type == XmlParserTagType::CLOSE)
			tag = Tag::WIDGET_CLOSE;
	} else if (name == "path-info"sv) {
		tag = Tag::WIDGET_PATH_INFO;
	} else if (name == "param"sv ||
		   name == "parameter"sv) {
		tag = Tag::WIDGET_PARAM;
		widget.param.name.Clear();
		widget.param.value.Clear();
	} else if (name == "header"sv) {
		tag = Tag::WIDGET_HEADER;
		widget.param.name.Clear();
		widget.param.value.Clear();
	} else if (name == "view"sv) {
		tag = Tag::WIDGET_VIEW;
	} else {
		tag = Tag::IGNORE;
		return false;
	}

	return true;
}

bool
WidgetContainerParser::OnXmlTagStart(const XmlParserTag &xml_tag) noexcept
{
	if (tag == Tag::SCRIPT &&
	    !StringIsEqualIgnoreCase(xml_tag.name, "script"sv))
		/* workaround for bugged scripts: ignore all closing tags
		   except </SCRIPT> */
		return false;

	tag = Tag::IGNORE;

	if (widget.widget != nullptr)
		/* no substitution may be registered inside a
		   <c:widget> element */
		return OnStartElementInWidget(xml_tag.type, xml_tag.name);

	if (xml_tag.type == XmlParserTagType::PI)
		return OnProcessingInstruction(xml_tag.name);

	if (OnXmlTagStart2(xml_tag)) {
		return true;
	} else if (xml_tag.name == "c:widget"sv) {
		if (ctx->widget_registry == nullptr)
			return false;

		if (xml_tag.type == XmlParserTagType::CLOSE) {
			assert(widget.widget == nullptr);
			return false;
		}

		tag = Tag::WIDGET;
		widget.widget = MakeWidget(widget.pool, nullptr);
		widget.params.Clear();

		widget.widget->parent = &container;

		return true;
	} else if (StringIsEqualIgnoreCase(xml_tag.name, "script"sv)) {
		tag = Tag::SCRIPT;
		return true;
	} else {
		return false;
	}
}

[[gnu::pure]]
static constexpr bool
IsValidWidgetId(std::string_view id) noexcept
{
	return CheckCharsNonEmpty(id, [](char ch) noexcept {
		return IsAlphaNumericASCII(ch) ||
			ch == '-' || ch == '_' || ch == '.';
	});
}

static void
parser_widget_attr_finished(Widget &widget,
			    std::string_view name, std::string_view value)
{
	if (name == "type"sv) {
		if (value.empty())
			throw std::runtime_error("empty widget class name");

		if (widget.class_name != nullptr)
			throw std::runtime_error("duplicate widget 'type' attribute");

		widget.SetClassName(value);
	} else if (name == "id"sv) {
		if (!value.empty()) {
			if (!IsValidWidgetId(value))
				throw std::runtime_error("malformed widget 'id' attribute");

			widget.SetId(value);
		}
	} else if (name == "display"sv) {
		if (value == "inline"sv)
			widget.display = Widget::Display::INLINE;
		else if (value == "none"sv)
			widget.display = Widget::Display::NONE;
		else
			throw std::runtime_error("Invalid widget 'display' attribute");
	} else if (name == "session"sv) {
		if (value == "resource"sv)
			widget.session_scope = Widget::SessionScope::RESOURCE;
		else if (value == "site"sv)
			widget.session_scope = Widget::SessionScope::SITE;
		else
			throw std::runtime_error("Invalid widget 'session' attribute");
	}
}

void
WidgetContainerParser::OnXmlAttributeFinished(const XmlParserAttribute &attr) noexcept
{
	switch (tag) {
	case Tag::NONE:
	case Tag::IGNORE:
	case Tag::OTHER:
	case Tag::WIDGET_CLOSE:
		break;

	case Tag::WIDGET:
		assert(widget.widget != nullptr);

		try {
			parser_widget_attr_finished(*widget.widget,
						    attr.name, attr.value);
		} catch (...) {
			container.logger(2, std::current_exception());
			CancelWidget();
		}

		break;

	case Tag::WIDGET_PARAM:
	case Tag::WIDGET_HEADER:
		assert(widget.widget != nullptr);

		if (attr.name == "name"sv) {
			widget.param.name.Set(attr.value);
		} else if (attr.name == "value"sv) {
			widget.param.value.Set(attr.value);
		}

		break;

	case Tag::WIDGET_PATH_INFO:
		assert(widget.widget != nullptr);

		if (attr.name == "value"sv) {
			const char *path_info =
				uri_compress(widget.pool,
					     p_strdup(widget.pool, attr.value));
			if (path_info == nullptr) {
				container.logger(3, "invalid widget path info");
				return;
			}

			widget.widget->from_template.path_info = path_info;
		}

		break;

	case Tag::WIDGET_VIEW:
		assert(widget.widget != nullptr);

		if (attr.name == "name"sv) {
			if (attr.value.empty()) {
				container.logger(2, "empty view name");
				return;
			}

			widget.widget->from_template.view_name =
				p_strdup(widget.pool, attr.value);
		}

		break;

	case Tag::IMG:
	case Tag::A:
	case Tag::FORM:
	case Tag::SCRIPT:
	case Tag::PARAM:
	case Tag::META_REFRESH:
	case Tag::META_URI_CONTENT:
	case Tag::REWRITE_URI:
	case Tag::STYLE:
	case Tag::STYLE_PROCESS:
	case Tag::META:
		break;
	}
}

/**
 * @param name the header name; must be lower-case, because the
 * reserved names are compared case-sensitively
 */
[[gnu::pure]]
static bool
IsAllowedWidgetHeader(std::string_view name) noexcept
{
	/* name must start with "X-" */
	if (!SkipPrefixIgnoreCase(name, "x-"sv))
		return false;

	/* refuse to set headers in our own namespace, because those
	   are generated by us and the widget server is supposed to be
	   able to trust them (e.g. "x-cm4all-beng-user") */
	if (SkipPrefixIgnoreCase(name, "cm4all-"sv)) {
		if (name == "althost"sv ||
		    StringStartsWithIgnoreCase(name, "beng-"sv) ||
		    name == "chain"sv ||
		    name == "csrf-token"sv ||
		    name == "host"sv ||
		    name == "https"sv ||
		    name == "docroot"sv ||
		    StringStartsWithIgnoreCase(name, "widget-"sv))
			return false;

		/* note: x-cm4all-view is still allowed for now
		   because at least one widget abuses it (and relies
		   on it being allowed) */

		/* fall through to the alphabet check */
	}

	/* ... and neither in the "X-Forwarded-" namespace, which we
	   generate as well (and which becomes REMOTE_ADDR, for
	   exampple) */
	if (StringStartsWithIgnoreCase(name, "forwarded-"sv))
		return false;

	/* the rest must be letters, digits or dash */
	return CheckCharsNonEmpty(name, [](char ch) noexcept {
		return IsAlphaNumericASCII(ch) || ch == '-';
	});
}

static bool
expansible_buffer_append_uri_escaped(ExpansibleBuffer &buffer,
				     std::string_view value) noexcept
{
	std::byte *w = buffer.BeginWrite(value.size() * 3);
	if (w == nullptr)
		return false;

	char *escaped = reinterpret_cast<char *>(w);
	size_t length = UriEscape(escaped, value);
	buffer.CommitWrite(length);
	return true;
}

bool
WidgetContainerParser::OnXmlTagFinished(const XmlParserTag &xml_tag) noexcept
{
	if (tag == Tag::WIDGET || tag == Tag::WIDGET_CLOSE) {
		if (xml_tag.type == XmlParserTagType::OPEN || xml_tag.type == XmlParserTagType::SHORT) {
			if (!WantWidget(*widget.widget)) {
				CancelWidget();
				return true;
			}

			widget.start_offset = xml_tag.start;
		} else if (widget.widget == nullptr)
			return true;

		assert(widget.widget != nullptr);

		if (xml_tag.type == XmlParserTagType::OPEN)
			return true;

		return WidgetElementFinished(xml_tag,
					     std::exchange(widget.widget,
							   nullptr));
	} else if (tag == Tag::WIDGET_PARAM) {
		assert(widget.widget != nullptr);

		if (widget.param.name.IsEmpty())
			return true;

		const TempPoolLease tpool;

		auto value = widget.param.value.ReadStringView();
		if (value.find('&') != value.npos)
			value = unescape_dup(*tpool, html_escape_class, value);

		if (!widget.params.IsEmpty())
			widget.params.Write("&"sv);

		const auto name = widget.param.name.ReadStringView();
		expansible_buffer_append_uri_escaped(widget.params, name);

		widget.params.Write("="sv);

		expansible_buffer_append_uri_escaped(widget.params, value);
	} else if (tag == Tag::WIDGET_HEADER) {
		assert(widget.widget != nullptr);

		if (xml_tag.type == XmlParserTagType::CLOSE)
			return true;

		/* HTTP header names are case insensitive; normalize
		   the name before checking it, and store the very
		   same string, which is also how StringMap stores
		   (and compares) header names */
		const char *const name =
			p_strdup_lower(widget.pool,
				       widget.param.name.ReadStringView());

		if (!IsAllowedWidgetHeader(name)) {
			container.logger(3, "invalid widget HTTP header name");
			return true;
		}

		if (widget.widget->from_template.headers == nullptr)
			widget.widget->from_template.headers = strmap_new(&widget.pool);

		char *value = widget.param.value.StringDup(widget.pool);
		if (strchr(value, '&') != nullptr) {
			size_t length = unescape_inplace(&html_escape_class,
							 value, strlen(value));
			value[length] = 0;
		}

		if (!IsValidHttpHeaderValue(value)) {
			container.logger(3, "invalid widget HTTP header value");
			return true;
		}

		widget.widget->from_template.headers->Add(widget.pool,
							  name, value);
	} else if (tag == Tag::SCRIPT) {
		tag = Tag::NONE;
	}

	return true;
}
