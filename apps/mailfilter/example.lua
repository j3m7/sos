-- ~/mailrules.lua: the rules of each account, by its name in SOS (`mail accounts`).
return {
  work = {
    { from = "boss@example.com", keep = true },             -- stays, whatever the rules below say
    { list = "sos-dev", move = "Lists/sos-dev" },
    { from = { "github.com", "gitlab.com" }, move = "Code" },
    { from = "shop.example", subject = { "invoice", "receipt" }, move = "Receipts" },
    { header = { "Precedence", "bulk" }, move = "Bulk" },
    { match = function(m) return #m.to > 20 end, move = "Bulk" },
  },
}
