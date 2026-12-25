#include "html/xml_parser.h"

#include "dump.h"
#include "html/serialize.h"
#include "test.h"

namespace {

using namespace twb;

// The document as XML again, or the error.
std::string again(std::string_view text) {
  dom::Document d;
  if (const auto e = html::parseXml(d, text)) return "error " + std::to_string(e->line) + ":" + std::to_string(e->column) + " " + e->message;
  return html::serializeXml(d, true);
}
bool fails(std::string_view text) { return again(text).starts_with("error"); }

TEST(xml_documents) {
  EXPECT_EQ(again("<?xml version='1.0'?>\n<!-- c --><a  b = 'x&lt;\"'\n c=\"\ty\"><d/>t&#65;&#x42;&amp;<![CDATA[<&]]></a>\n<?p  q r?>"),
            "<!-- c --><a b=\"x&lt;&quot;\" c=\" y\"><d/>tAB&amp;<![CDATA[<&]]></a><?p q r?>");
  EXPECT_EQ(again("\xEF\xBB\xBF<a>x\r\ny\rz</a>"), "<a>x\ny\nz</a>");
  EXPECT_EQ(again("<!DOCTYPE svg PUBLIC '-//W3C//DTD SVG 1.1//EN' 'http://x/svg11.dtd'><svg/>"),
            "<!DOCTYPE svg PUBLIC \"-//W3C//DTD SVG 1.1//EN\" \"http://x/svg11.dtd\"><svg/>");
}

TEST(xml_entities) {
  EXPECT_EQ(again("<!DOCTYPE a [<!ENTITY x 'one'><!ENTITY y '&x;<b>&#38;x;</b>'><!ELEMENT a (b)*> <!-- ] --> ]><a t='&x;'>-&y;-</a>"),
            "<!DOCTYPE a><a t=\"one\">-one<b>one</b>-</a>");
  EXPECT_EQ(again("<!DOCTYPE html><p>&nbsp;&copy;</p>"), "<!DOCTYPE html><p>\u00A0\u00A9</p>");
  EXPECT(fails("<p>&nbsp;</p>"));
  EXPECT(fails("<!DOCTYPE a [<!ENTITY x '&y;'><!ENTITY y '&x;'>]><a>&x;</a>"));
  EXPECT(fails("<!DOCTYPE a [<!ENTITY x '<b>'>]><a>&x;</b></a>"));
  // What would grow without end.
  std::string laughs = "<!DOCTYPE a [<!ENTITY e0 'haha'>";
  for (int i = 1; i < 8; ++i) {
    laughs += "<!ENTITY e" + std::to_string(i) + " '";
    for (int k = 0; k < 20; ++k) laughs += "&e" + std::to_string(i - 1) + ";";
    laughs += "'>";
  }
  EXPECT(fails(laughs + "]><a>&e7;</a>"));
}

TEST(xml_namespaces) {
  dom::Document d;
  EXPECT(!html::parseXml(d, "<svg xmlns='http://www.w3.org/2000/svg' xmlns:x='http://www.w3.org/1999/xlink'><use x:href='#a'/>"
                            "<h:p xmlns:h='http://www.w3.org/1999/xhtml'/><o xmlns='urn:o'/><g xmlns=''/></svg>"));
  const dom::Element& svg = *d.documentElement();
  EXPECT(svg.ns() == dom::Namespace::Svg);
  const dom::Element* e = dom::asElement(svg.firstChild());
  EXPECT(e->ns() == dom::Namespace::Svg);
  EXPECT_EQ(e->attributes()[0].ns(), dom::kXlinkUri);
  e = dom::asElement(e->nextSibling());
  EXPECT(e->isHtml("p"));
  e = dom::asElement(e->nextSibling());
  EXPECT_EQ(e->nsUri(), "urn:o");
  e = dom::asElement(e->nextSibling());
  EXPECT_EQ(e->nsUri(), "");
  EXPECT_EQ(html::serializeXml(d, true),
            "<svg xmlns=\"http://www.w3.org/2000/svg\" xmlns:x=\"http://www.w3.org/1999/xlink\"><use x:href=\"#a\"/>"
            "<h:p xmlns:h=\"http://www.w3.org/1999/xhtml\"></h:p><o xmlns=\"urn:o\"/><g xmlns=\"\"/></svg>");
  EXPECT(fails("<x:a/>"));
  EXPECT(fails("<a x:b=''/>"));
}

TEST(xml_errors) {
  for (const char* s : {"", "x", "<a>", "<a></b>", "<a/><b/>", "<a/>x", "<a b=c/>", "<a b/>", "<a b='1' b='2'/>", "<a b='<'/>", "<a>&x;</a>", "<a>&</a>",
                        "<a>]]></a>", "<a>&#0;</a>", "<a>&#xD800;</a>", "<a><!-- </a>", "<a/><!DOCTYPE a>", " <?xml version='1.0'?><a/>", "<a", "<a b='",
                        "<!DOCTYPE a [", "<a>\x01</a>", "< a/>", "<a b='1'c='2'/>",
                        "<!DOCTYPE a PUBLIC '\"' ''><a/>", "<a xmlns:x='http://www.w3.org/2000/xmlns/'/>", "<a xmlns:x='http://www.w3.org/XML/1998/namespace'/>",
                        "<a xmlns:xml='y'/>", "<a xmlns:xmlns='y'/>"}) {
    EXPECT(fails(s));
  }
  EXPECT(!fails("<a xmlns:xml='http://www.w3.org/XML/1998/namespace'/>"));
  EXPECT(again("<a>\n <b></c>").starts_with("error 2:"));
  // What came before the error stays.
  dom::Document d;
  EXPECT(html::parseXml(d, "<a>x<b/></c>").has_value());
  EXPECT_EQ(html::serializeXml(d, true), "<a>x<b/></a>");
  std::string deep;
  for (int i = 0; i < 100000; ++i) deep += "<a>";
  EXPECT(fails(deep));
}

TEST(xml_stops_at_scripts) {
  dom::Document d;
  html::XmlParser parser(d, true);
  parser.write("<html xmlns='http://www.w3.org/1999/xhtml'><script>1</script><p/>");
  parser.write("<script src='x'/><q/></html>");
  EXPECT(!parser.isPaused());
  parser.finish();
  EXPECT(parser.isPaused());
  EXPECT_EQ(parser.takeScript()->textContent(), "1");
  EXPECT(!d.documentElement()->lastChild()->nextSibling() && dom::asElement(d.documentElement()->lastChild())->isScript());
  parser.resume();
  EXPECT(parser.takeScript()->hasAttribute("src"));
  parser.resume();
  EXPECT(!parser.isPaused() && !parser.error());
  EXPECT(dom::asElement(d.documentElement()->lastChild())->isHtml("q"));
}

}  // namespace
