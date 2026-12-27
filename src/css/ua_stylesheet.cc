#include "css/ua_stylesheet.h"

namespace twb::css {
namespace {

// dir and hidden attributes are handled with the presentational attributes.
constexpr std::string_view kRules = R"css(
area, base, basefont, datalist, head, link, meta, noembed, noframes, param, rp, script, style,
template, title { display: none; }
input[type=hidden i] { display: none !important; }
noscript { display: inline; }
@media (scripting) { noscript { display: none !important; } }

slot { display: contents; }
html, body, address, article, aside, blockquote, center, dd, details, dialog, dir, div, dl, dt,
fieldset, figcaption, figure, footer, form, h1, h2, h3, h4, h5, h6, header, hgroup, hr, legend,
listing, main, menu, nav, ol, optgroup, option, p, plaintext, pre, search, section, summary, ul,
xmp, frameset, frame { display: block; }

svg:not(:root), symbol, marker, pattern, foreignObject { overflow: hidden; }
svg a:any-link { color: inherit; text-decoration: none; }
svg text, svg foreignObject { text-indent: 0; }
parsererror { display: block; margin: 1em; padding: 1em; border: 2px solid #c00; background: #fee; color: #000; font: 16px sans-serif; }
body { margin: 8px; }
address, cite, dfn, em, i, var { font-style: italic; }
b, strong { font-weight: bolder; }
blockquote, figure { margin: 1em 40px; }
center { text-align: -webkit-center; }
dialog:not([open]) { display: none; }
dialog { position: absolute; inset-inline: 0; margin: auto; border: solid; padding: 1em;
  background-color: canvas; color: canvastext; }

listing, plaintext, pre, xmp { font-family: monospace; white-space: pre; margin-block: 1em; }
code, kbd, samp, tt { font-family: monospace; }
p, dl { margin-block: 1em; }
big { font-size: larger; }
small, sub, sup { font-size: smaller; }
sub { vertical-align: sub; }
sup { vertical-align: super; }
mark { background-color: mark; color: marktext; }
abbr[title], acronym[title] { text-decoration: underline; }
ins, u { text-decoration: underline; }
del, s, strike { text-decoration: line-through; }
nobr { white-space: nowrap; }
rt { font-size: 50%; }
q::before { content: open-quote; }
q::after { content: close-quote; }

:any-link { color: linktext; text-decoration: underline; cursor: pointer; }
:any-link:active { color: activetext; }

h1 { font-size: 2em; margin-block: 0.67em; font-weight: bold; }
h2 { font-size: 1.5em; margin-block: 0.83em; font-weight: bold; }
h3 { font-size: 1.17em; margin-block: 1em; font-weight: bold; }
h4 { font-size: 1em; margin-block: 1.33em; font-weight: bold; }
h5 { font-size: 0.83em; margin-block: 1.67em; font-weight: bold; }
h6 { font-size: 0.67em; margin-block: 2.33em; font-weight: bold; }

dd { margin-inline-start: 40px; }
dir, menu, ol, ul { margin-block: 1em; padding-inline-start: 40px; }
:is(dir, menu, ol, ul, dl) :is(dir, menu, ol, ul, dl) { margin-block: 0; }
li { display: list-item; text-align: match-parent; }
dir, menu, ul { list-style-type: disc; }
ol { list-style-type: decimal; }
:is(dir, menu, ol, ul) :is(dir, menu, ul) { list-style-type: circle; }
:is(dir, menu, ol, ul) :is(dir, menu, ol, ul) :is(dir, menu, ul) { list-style-type: square; }

table { display: table; box-sizing: border-box; border-spacing: 2px; border-collapse: separate; text-indent: initial; }
caption { display: table-caption; text-align: -webkit-center; }
colgroup { display: table-column-group; }
colgroup[hidden] { visibility: collapse; }
col { display: table-column; }
thead { display: table-header-group; vertical-align: middle; }
tbody { display: table-row-group; vertical-align: middle; }
tfoot { display: table-footer-group; vertical-align: middle; }
tr { display: table-row; vertical-align: inherit; }
table > tr { vertical-align: middle; }
td, th { display: table-cell; vertical-align: inherit; padding: 1px; }
th { font-weight: bold; text-align: -twb-center-unless-set; }

hr { color: gray; border: 1px inset; margin-block: 0.5em; margin-inline: auto; overflow: hidden; }
fieldset { margin-inline: 2px; border: 2px groove threedface; padding: 0.35em 0.75em 0.625em; }
legend { padding-inline: 2px; }
iframe { border: 2px inset; }
optgroup { font-weight: bold; }
option { padding-inline: 2px; white-space: nowrap; }
optgroup > option { font-weight: normal; padding-inline-start: 1em; }
summary { display: list-item; list-style: inside; }
details:not([open]) > :not(summary) { display: none; }
audio:not([controls]) { display: none; }
marquee { display: inline-block; text-align: initial; }

input, select, button, textarea, meter, progress { display: inline-block; }
input, select, button, textarea { margin: 0; font: 13.3333px sans-serif; letter-spacing: initial;
  word-spacing: initial; text-transform: initial; text-indent: initial; text-align: initial;
  color: fieldtext; background-color: field; border: 1px solid buttonborder; padding: 1px 2px;
  cursor: text; white-space: normal; }
input { overflow: clip; white-space: pre; }
textarea { font-family: monospace; line-height: 1.2; white-space: pre-wrap; overflow-wrap: break-word;
  padding: 2px; overflow: auto; }
select { box-sizing: border-box; border-radius: 3px; cursor: default; white-space: pre; }
select:not([multiple], [size]) { padding: 1px 20px 1px 4px; }
select > :not(option, optgroup) { display: none; }
option:checked { background-color: accentcolor; color: accentcolortext; }
option:disabled { color: graytext; }
button, input:is([type=button i], [type=submit i], [type=reset i], [type=color i]) {
  box-sizing: border-box; padding: 1px 6px; border-radius: 3px; text-align: center;
  color: buttontext; background-color: buttonface; cursor: default; }
input:is([type=checkbox i], [type=radio i]) { box-sizing: border-box; width: 13px; height: 13px;
  margin: 3px 3px 3px 4px; padding: 0; cursor: default; }
input[type=radio i] { border-radius: 50%; margin: 3px 3px 0 5px; }
input:is([type=checkbox i], [type=radio i]) { border-color: #767676; border-radius: 2px; }
input[type=radio i] { border-radius: 50%; }
input:is([type=checkbox i], [type=radio i]):is(:checked, :indeterminate):enabled {
  background-color: accentcolor; border-color: accentcolor; }
input[type=color i] { width: 44px; height: 23px; }
input[type=range i] { width: 129px; height: 16px; margin: 2px; }
input[type=file i], input[type=image i], input[type=range i] { border: none; padding: 0;
  background-color: transparent; cursor: default; }
input[type=image i] { cursor: pointer; }
input[type=file i] { white-space: nowrap; overflow: hidden; text-overflow: ellipsis; }
::file-selector-button { display: inline-block; box-sizing: border-box; padding: 1px 6px;
  margin-inline-end: 6px; border: 1px solid buttonborder; border-radius: 3px; color: buttontext;
  background-color: buttonface; cursor: default; }
:is(input, select, button, textarea):disabled { color: graytext; cursor: default; }
meter, progress { box-sizing: border-box; height: 1em; width: 10em; vertical-align: -0.2em;
  background-color: buttonface; border: 1px solid buttonborder; }
:focus-visible { outline: auto 1px; }
)css";

constexpr std::string_view kQuirksRules = R"css(
table { font-weight: initial; font-style: initial; font-size: initial; line-height: initial;
  white-space: initial; text-align: initial; }
form { margin-block-end: 1em; }
input:not([type=image i]) { box-sizing: border-box; }
)css";

}  // namespace

const Stylesheet::Rules& builtInRules() {
  static const auto* rules = new std::shared_ptr(parseBuiltIn(kRules));
  return **rules;
}

const Stylesheet::Rules& builtInQuirksRules() {
  static const auto* rules = new std::shared_ptr(parseBuiltIn(kQuirksRules));
  return **rules;
}

}  // namespace twb::css
