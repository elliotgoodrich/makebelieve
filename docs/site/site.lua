-- Turns a page written for GitHub into one of the website's:
--
--   * its first heading becomes the page's title, and its first paragraph the
--     description that search engines show;
--   * links to other pages go to their HTML, and links out of docs/ to GitHub;
--   * an `include` code block is replaced by the file it names; and
--   * the navigation in nav.yaml learns which page this is.

local repository = "https://github.com/elliotgoodrich/makebelieve/blob/main/"
local stringify = pandoc.utils.stringify
local current = PANDOC_STATE.input_files[1]:match("([^/\\]+)%.md$")

local function link(el)
  if el.target:match("^%a[%w+.-]*:") or el.target:match("^#") then
    return nil
  end
  local outside = el.target:match("^%.%./(.+)$")
  if outside then
    el.target = repository .. outside
    return el
  end
  local page, anchor = el.target:match("^([%w-]+)%.md(#?.*)$")
  if not page then
    error("cannot tell where " .. el.target .. " links to")
  end
  el.target = page .. ".html" .. anchor
  return el
end

local function include(el)
  if el.classes[1] ~= "include" then
    return nil
  end
  local path = el.text:match("^%s*(.-)%s*$")
  local file = assert(io.open(path, "r"))
  local text = file:read("a")
  file:close()
  return pandoc.CodeBlock(text:gsub("%s+$", ""), { class = "mb" })
end

local function navigate(meta)
  local previous, found
  for _, section in ipairs(meta.nav) do
    for _, entry in ipairs(section.pages) do
      entry.href = stringify(entry.page) .. ".html"
      if found and not meta.next then
        meta.next = { href = entry.href, title = entry.title }
      elseif stringify(entry.page) == current then
        found = true
        entry.current = true
        meta.previous = previous
      end
      previous = { href = entry.href, title = entry.title }
    end
  end
  if not found then
    error(current .. ".md is not in site/nav.yaml")
  end
end

function Pandoc(doc)
  navigate(doc.meta)
  doc.meta.home = current == "index"
  doc.meta.source = repository .. "docs/" .. current .. ".md"

  local heading = doc.blocks[1]
  if not heading or heading.t ~= "Header" or heading.level ~= 1 then
    error(current .. ".md must start with a # heading")
  end
  doc.meta.title = pandoc.MetaInlines(heading.content)
  doc.meta.pagetitle = stringify(heading)
  doc.blocks:remove(1)
  for _, block in ipairs(doc.blocks) do
    if block.t == "Para" then
      doc.meta.description = stringify(block)
      break
    end
  end

  return doc:walk({ Link = link, CodeBlock = include })
end
