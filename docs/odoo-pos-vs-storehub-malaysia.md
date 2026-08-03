# Odoo POS vs StoreHub — Malaysian Client Evaluation

**Prepared:** August 2026
**Situation:** Client currently runs StoreHub. Question is whether to switch to Odoo POS.
**Verdict up front:** **Do not switch the point of sale. Consider adding Odoo behind it.**

> **Superseded for this client — see §13.** Sections 1–12 are the general comparison. Once the
> client's profile was narrowed (booking-led; no multi-entity, no B2B, no delivery aggregators),
> the recommendation changed to a conditional **move to Odoo**. Where §13 conflicts with anything
> above, §13 governs.

---

## 1. Scope and assumptions

This memo assumes a Malaysian SME running StoreHub as its counter/front-of-house system —
StoreHub's core market is single- and multi-outlet F&B and retail. Two variables were not
supplied and they move the answer, so both are handled explicitly in §9:

- **Annual turnover** — decides whether LHDN e-Invoicing is mandatory at all (see §3).
- **Industry and back-office complexity** — a café chain and a retailer with a central
  kitchen, a wholesale arm and three legal entities get different answers.

All prices below are **indicative list figures for budgeting only**. Both vendors quote
custom. Get written quotes before committing.

---

## 2. Scorecard

Weights reflect what actually determines success for a counter-operating Malaysian SME:
compliance and uptime dominate, because a POS that is down or non-compliant costs money
immediately, while a missing ERP feature costs money slowly.

| Category | Weight | StoreHub | Odoo POS | Winner |
|---|---:|---:|---:|---|
| Malaysian regulatory compliance | 20% | **8.5** | 8.0 | StoreHub (narrowly) |
| Hassle (implement, migrate, maintain) | 15% | **8.5** | 4.5 | StoreHub |
| Ease of use — user/cashier side | 15% | **9.0** | 6.5 | StoreHub |
| Reliability (offline, power outages) | 20% | **8.5** | 5.0 | StoreHub |
| Use-case coverage | 15% | 6.0 | **9.5** | Odoo |
| Ease of payment methods | 15% | **9.0** | 6.0 | StoreHub |
| **Weighted total** | 100% | **8.3 / 10** | **6.6 / 10** | **StoreHub** |

Use-case coverage assumes a business that wants online bookings settling at the till (see §12).
StoreHub has no booking engine at all, which is why it scores 6.0 there.

**Separate score, different question:** Odoo evaluated as a *back-office ERP* sitting behind
an existing POS — accounting, purchasing, stock, manufacturing, multi-entity — scores
**8.5 / 10**. Odoo's weakness is not the software. It is Odoo *at the counter*, in a
Malaysian shop, on Malaysian power and Malaysian broadband.

---

## 3. Malaysian regulatory compliance — StoreHub 8.5 / Odoo 8.0

### The rules as they stand in August 2026

| Phase | Turnover band | Mandatory from | Grace period ended |
|---|---|---|---|
| 1 | > RM100m | 1 Aug 2024 | 31 Jan 2025 |
| 2 | RM25m–RM100m | 1 Jan 2025 | 30 Jun 2025 |
| 3 | RM5m–RM25m | 1 Jul 2025 | 31 Dec 2025 |
| 4 | RM1m–RM5m | 1 Jan 2026 | 30 Jun 2026 |

Three points that matter more than the table:

1. **Businesses under RM1m annual turnover are fully exempt.** The exemption threshold was
   raised from RM500k to RM1m effective 1 January 2026, and the planned Phase 5 was
   cancelled after the 7 December 2025 announcement. *If the client is under RM1m, this
   entire category is close to irrelevant and should be weighted down.*
2. **The RM10,000 rule.** Since 1 January 2026, any single transaction above RM10,000
   requires its own individual, buyer-identified e-Invoice. It may **not** be swept into the
   monthly consolidated e-Invoice, and the relaxation period never covered this. Relevant if
   the client sells high-ticket items (furniture, electronics, jewellery, bulk catering).
3. **SST is separate and unchanged by any of this.** F&B service tax registration threshold
   is RM1.5m at 6%; most other services are RM500k at 8%. Both systems handle tax rates at
   item level; neither files the SST-02 for you.

### StoreHub

**Pros**
- Purpose-built for LHDN. Appoint StoreHub as intermediary on MyTax once, and submission of
  invoices, credit notes and refunds runs in the background.
- Unrequested transactions are auto-consolidated and submitted monthly — no one has to
  remember to press anything by the 7th.
- **The customer self-service flow is the single best thing either vendor offers here.** The
  receipt carries a QR code (or an email link); the customer fills in their own TIN/BRN and
  gets a validated e-Invoice back in ~30 seconds. Your cashier never types a tax number and
  never holds up the queue. This is a genuine operational advantage, not marketing.
- Refunds through the POS "Issue Refund" function automatically generate the LHDN credit note.
- Included in the standard subscription — no separate compliance module fee.

**Cons**
- **72-hour cancellation window.** Once approved, an e-Invoice can only be cancelled within
  72 hours; after that (or after monthly consolidation) you must refund instead. Staff
  discipline issue, not a software fault, but it bites.
- **Manual cash refunds bypass LHDN entirely.** If a staff member hands back cash from the
  drawer without using the refund function, your submission is wrong. Needs an SOP.
- StoreHub's public documentation does not address the RM10,000 individual-invoice rule.
  **Verify this in writing before relying on it** if the client has transactions of that size.
- Compliance coverage stops at the POS. StoreHub does not issue B2B e-Invoices, self-billed
  e-Invoices for foreign suppliers, or handle purchase-side obligations.

### Odoo

**Pros**
- Official MyInvois API integration since v17, via `l10n_my_edi`, with
  `l10n_my_edi_pos` specifically adding POS support for both individual and consolidated
  e-Invoices plus refund notes. Validated documents get the MyInvois QR on the PDF.
- **Covers the whole company, not just the till.** B2B invoices, credit and debit notes,
  self-billing, purchases, and the SST reporting all live in the same ledger. If the client
  has a wholesale or B2B side, StoreHub simply does not address it and Odoo does.
- Tax type mapping, exemption reasons and MSIC/classification codes are first-class fields,
  so an audit trail is easy to produce.

**Cons**
- **Setup is a project, not a checkbox.** Company TIN (with ROB suffix where applicable),
  five-digit MSIC code, Malaysian Customs Tariff Code on every *good*, Malaysian Service Type
  Code on every *service*, tax-type mapping, exemption reasons, customer state/phone/ID
  fields, plus registering Odoo as an intermediary on MyTax. Get one product code wrong and
  submissions reject.
- **No consumer self-service portal out of the box.** Consolidated invoicing is a periodic
  action over a date range; an individual e-Invoice at the counter means the cashier attaches
  a customer record with a valid TIN. At a busy till that is a real bottleneck compared to
  StoreHub's QR.
- Compliance quality is a direct function of implementation-partner quality. There are more
  ways to get it wrong.

**Call:** StoreHub wins for a pure B2C counter operation on ease and the self-service flow.
**Odoo wins outright if the client has meaningful B2B, purchase-side or self-billing
obligations**, because StoreHub does not cover those at all and the client is presumably
handling them manually today.

---

## 4. Hassle — StoreHub 8.5 / Odoo 4.5

This is the widest gap in the comparison and the one most often underestimated.

**StoreHub:** sign up, hardware ships, local onboarding and training, live in days to about
two weeks. Support 08:30–22:30, 365 days, local languages. Updates are pushed automatically.
Weakness: support hours don't cover 24-hour operations, and it's a rented platform — you get
the roadmap they build.

**Odoo:** realistically requires a local implementation partner. Budget **4–12 weeks** and a
**five-figure ringgit implementation fee** for POS plus accounting, on top of licences.
Then it recurs: version upgrades every two to three years are projects in their own right,
and heavier if anything was customised. Odoo Community avoids licence fees but shifts hosting,
patching and upgrade work onto you or a partner.

**Plus the migration itself, which is pure cost with no new revenue:** exporting products,
variants, customers and loyalty balances out of StoreHub; rebuilding the menu/catalogue;
re-appointing the intermediary on MyTax; renegotiating card acquiring; retraining every
cashier; and running both systems in parallel through at least one month-end close so you can
prove the consolidated e-Invoice submitted correctly.

---

## 5. Ease of use, user side — StoreHub 9.0 / Odoo 6.5

**StoreHub:** purpose-built Android tablet app. Large touch targets, few paths, designed for
staff turnover. New cashiers are productive fast. BackOffice is deliberately shallow and a
shop manager can run it without training.

**Odoo:** the POS screen itself is competent — floor plans, table management, split bills,
kitchen printers, self-order are all there and mature in recent versions, and the browser
model means it runs on almost any hardware. Two real drawbacks: adding an individual
e-Invoice at the counter costs clicks, and behind the POS sits a full ERP. A manager who just
wants to change a price or check yesterday's takings faces an interface built for accountants.

One genuine Odoo cost advantage: **cashiers do not need paid user licences.** With
"Multi Employees per Session", staff log in by badge or PIN as employee records, not database
users. Only back-office staff consume licences.

---

## 6. Reliability: offline and power outages — StoreHub 8.5 / Odoo 5.0

For a Malaysian retail floor this is the decisive category, and it is where Odoo is genuinely
weak. Thunderstorm-season TNB outages and fibre drops are normal operating conditions here,
not edge cases.

**StoreHub:** offline-first by design. Auto-offline mode keeps the register selling when the
network drops and syncs on reconnect. Tablets have their own batteries, so a short power cut
does not stop the till if the network is on 4G. Limits: stock levels and new products won't
update until sync, variants/pricing must be set in BackOffice beforehand, and card terminals
still need connectivity — that last one is true of every provider on earth.

**Odoo:** the limitation is architectural, not a bug.
- **A POS session cannot be opened offline.** If the internet is down at opening time, you
  cannot start trading. An already-open session continues; a new one does not.
- Offline orders sit in **browser local storage**. Close the browser wrong, clear the cache,
  or lose the device and unsynced orders can be lost.
- Only pre-loaded products/customers/config are available; stock and price changes don't
  reflect until reconnect. Automatic receipt printing may not work offline.
- Card payments through an integrated terminal need connectivity — same as everyone.

**Mitigations exist and work:** on-premise or Odoo.sh hosting with a local server, a dedicated
locked-down device instead of a shared browser, UPS on till and router, 4G failover. With all
of that in place Odoo's practical score rises to roughly **7**. But that is infrastructure
spend and IT discipline the client currently does not have to think about — which is precisely
the point of the score.

---

## 7. Use cases — StoreHub 6.0 / Odoo 9.5

**Where StoreHub is stronger (Malaysia-specific depth):**
- QR order & pay, Beep ordering/delivery, loyalty, CRM and campaign tools built in.
- **Native GrabFood / foodpanda / ShopeeFood integration** — orders land in the POS instead of
  being re-keyed from three tablets. Requires the Advanced or Pro plan and carries add-on and
  setup fees, but it exists and it works in this market today.
- Accounting hand-off to Xero, QuickBooks Online, AutoCount, SQL, ABSS, Financio — the tools
  Malaysian accountants actually use.

**Where StoreHub runs out of road:**
- Not an ERP. No manufacturing/BOM (a central kitchen or commissary is a spreadsheet), thin
  procurement, no full general ledger, limited multi-entity, limited custom workflow, reporting
  depth gated behind higher plans.
- No migration path for an existing e-commerce store — you run it separately.

**Where Odoo is stronger:** POS, inventory, purchasing, manufacturing with BOMs, full
accounting, CRM, e-commerce, projects, field service, HR — one database, multi-company,
multi-currency, and Studio for custom workflow. Central kitchen yield costing, franchise
consolidation, wholesale price lists and procurement approval chains are ordinary Odoo, and
are all effectively out of scope for StoreHub.

**Where Odoo is weaker for this market:** the native food-delivery connector is UrbanPiper-based
(Uber Eats, Talabat, Zomato, Swiggy) — **Malaysian aggregator coverage is not confirmed and
should be assumed absent** until proven, which means custom development or re-keying orders.
For an F&B client with meaningful GrabFood/foodpanda volume, this alone can decide the question.

---

## 8. Ease of payment methods — StoreHub 9.0 / Odoo 6.0

**StoreHub**
- StoreHub Pay: integrated chip-and-PIN reader, one-off reader cost, historically quoted at
  ~1.9% credit / ~1.2% debit. Current practice is a volume-based custom rate, with an
  **RM50/month terminal service charge if monthly card volume falls below RM5,000** — check
  this against the client's actual volume per outlet.
- DuitNow QR, MyDebit, and the local e-wallets (Touch 'n Go, GrabPay, Boost, ShopeePay) are
  covered, and bank-terminal partnerships (Maybank, CIMB, RHB) exist.
- Because it's integrated, the amount is never keyed twice and end-of-day reconciles cleanly.

**Odoo**
- Native terminal support: Adyen, DPO Pay, Ingenico, Mercado Pago, Mollie, Pine Labs, QFPay,
  Razorpay, SIX, Stripe, Tyro, Viva.com, Worldline.
- **Stripe Terminal is officially available in Malaysia in MYR** and integrates natively with
  Odoo POS — so integrated card payments are genuinely achievable, and this is better than the
  "no integration exists in Malaysia" story that circulated in earlier Odoo versions.
- **But:** Stripe's published Malaysian rate is 3% + RM1.00, materially above local acquirer
  pricing, and Stripe Terminal does not cover **DuitNow QR, MyDebit, or the local e-wallets**.
  In a market where those are a large share of consumer payments, the practical outcome is a
  Stripe reader for cards plus a separate bank terminal or QR standee beside it — with amounts
  keyed twice and reconciliation done by hand.
- Adyen is realistically closed to SMEs (volume minimums). Integrating a local acquirer
  (GHL/eGHL, Fiuu, iPay88) means a third-party module or custom development, with all the
  version-upgrade fragility that implies.

**Net:** Odoo can do integrated cards in Malaysia. It cannot yet match StoreHub on the local
payment mix at a local rate without custom work.

---

## 9. Should they switch?

### Recommendation: **No — not the POS.**

The client is on the right tool for the counter. StoreHub is better at the four things that
determine whether a shop trades tomorrow morning: it stays up when the line drops, cashiers can
use it, the e-Invoice flow puts data entry on the customer instead of your staff, and local
payments are integrated at local rates. Switching the POS to Odoo would trade all four away to
buy back-office capability — and there is a cheaper way to buy that capability.

### The better path: **hybrid**

Keep StoreHub at the front counter. Add Odoo behind it for whatever the client is currently
doing in spreadsheets — accounting, purchasing, stock across outlets, central-kitchen BOMs,
multi-entity consolidation. Odoo scores 8.5 in that role.

Two conditions if you do this:

1. **One system owns e-Invoicing per document type.** StoreHub keeps B2C/POS consolidated
   submissions; Odoo handles B2B and purchase-side. Do not let both submit the same document —
   duplicate submissions to MyInvois are painful to unwind inside the 72-hour window.
2. **Confirm the data bridge before signing anything.** StoreHub's integration surface is built
   around accounting hand-off, not general ERP sync. Scope the actual mechanism (API, scheduled
   export, middleware) with the Odoo partner *first*. This is the single most likely place for
   a hybrid plan to fall apart.

### Switch the POS to Odoo only if two or more of these are true

- A central kitchen, commissary or any real manufacturing — StoreHub has no BOM at all.
- A B2B/wholesale arm issuing per-invoice e-Invoices, currently handled manually.
- Multiple legal entities or franchisees needing consolidation.
- Regular transactions above RM10,000, if StoreHub cannot confirm individual-invoice handling
  in writing.
- StoreHub subscription plus add-ons across many outlets has grown until Odoo's licences plus
  amortised implementation genuinely undercut it — run this arithmetic, don't assume it.

### Do not switch if any of these are true

- Single or few outlets, straightforward retail or F&B.
- Meaningful GrabFood/foodpanda/ShopeeFood volume (no confirmed Malaysian connector in Odoo).
- No in-house IT and no appetite to own upgrades.
- Premises with unreliable power or broadband and no UPS/4G failover budget.
- Turnover under RM1m — the client is e-Invoice exempt, so the main "compliance" argument for
  switching evaporates entirely.

---

## 10. Indicative costs — verify all figures

| | StoreHub | Odoo |
|---|---|---|
| Software | ~RM122 (Starter) / ~RM235 (Advanced) / ~RM471 (Pro) per month, per outlet | Standard ~USD 31.10, Custom ~USD 61.00 per user/month billed yearly (list: 38.90 / 76.20). Odoo prices by geography — **ask for the Malaysian price list**. Community edition: no licence fee. |
| Cashier seats | Included | **Free** — employee badge/PIN login, no user licence |
| Implementation | Included / low | **Five figures RM** via partner, typical |
| Hardware | Bundled tablet/reader | IoT box, printers, terminals sourced separately |
| Card processing | ~1.9% credit / ~1.2% debit historically; now volume-quoted. RM50/mo if card volume < RM5,000/mo | Stripe MY published 3% + RM1.00; local acquirer = custom integration |
| Add-ons | Delivery integrations need Advanced/Pro + recurring and setup fees | Third-party modules, per-module |
| Ongoing | Updates included | Version upgrade projects every 2–3 years |

Odoo's licence line looks cheap next to StoreHub's. It is the implementation, integration and
upgrade lines that close the gap and usually cross it.

---

## 11. Open items to confirm with the client

1. Annual turnover — decides whether e-Invoicing is mandatory at all (RM1m exemption).
2. Industry and whether there is a central kitchen, wholesale arm, or second legal entity.
3. Any single transactions above RM10,000.
4. Number of outlets, registers, and back-office staff — drives both licence models.
5. Monthly card volume per outlet, and the current StoreHub Pay rate card.
6. GrabFood/foodpanda/ShopeeFood volume as a share of sales.
7. What is being run in spreadsheets today — that list *is* the Odoo business case.

---

## 12. Addendum — bookings and the Appointments question

Added after a follow-up: *if the client wants the Appointments module and similar, does
switching become the better call?*

**Working assumption for this section:** Odoo Appointments integrates natively with Odoo POS —
customer books online, pays a deposit, the appointment appears on the POS, balance settles at
the counter, one customer record throughout.

**StoreHub has no booking engine.** Its service-business offering is service menus, staff
clock-ins, customer service history, loyalty and analytics. There is no customer-facing
booking page, no deposits, no automated reminders, no room/chair/resource scheduling. A
service business on StoreHub is necessarily running a second system and a second customer list.

That is a genuine ceiling, and it drops StoreHub's use-case score from 7.0 to 6.0. It does not
change anything about offline reliability, implementation hassle, or the local payment mix —
which is why it narrows the gap without closing it.

### Same scores, three weightings

Base scores are identical across all three profiles. Only the weights change.

| Business shape | Weighting emphasis | StoreHub | Odoo | Verdict |
|---|---|---:|---:|---|
| **Counter-led** — café, restaurant, retail floor | Compliance 20, Reliability 20, Use cases 15, Ease 15, Hassle 15, Payments 15 | **8.3** | 6.6 | Stay |
| **Mixed** — counter plus a real appointment book | Use cases 30, Compliance 15, Reliability 15, Hassle 15, Payments 15, Ease 10 | **7.9** | 7.0 | Stay, add a booking tool |
| **Booking-led** — bookings are the business, plus stock/purchasing/second entity | Use cases 40, Compliance 15, Payments 15, Reliability 10, Ease 10, Hassle 10 | **7.6** | 7.5 | Toss-up |

In the booking-led profile Odoo trails by a tenth of a point, entirely on offline reliability.
**If the client funds UPS, 4G failover and local hosting, Odoo's reliability score moves from
5.0 to 7.0 and the total becomes 7.7 — ahead of StoreHub.** That infrastructure commitment,
not the software comparison, is the actual decision point for a booking-led business.

### The conclusion this leads to

- **One gap is a tool purchase; three gaps is a platform decision.** If bookings are the only
  thing missing, a dedicated booking product costs a rounding error against a POS migration.
  Do not replace a working till to buy one feature.
- **"Appointments, etc." is the important word.** Appointments alone does not justify the move.
  Appointments *plus* stock, purchasing, recipes, B2B invoicing and a second entity does —
  because at that point the cost of fragmentation exceeds the cost of migration.
- The switch triggers in §9 stand unchanged, with "no booking engine" added as a seventh.

---

## 13. Revised for the client's actual profile — supersedes §1–12

Client profile confirmed: **booking-led operation with a walk-in counter retained.** No
multi-entity requirement, no B2B sales, no delivery-aggregator channel.

### What this strikes from the analysis

| Removed | Was a point for | Effect |
|---|---|---|
| Multi-entity / consolidation | Odoo | Speculative benefit, now worth nothing |
| B2B and purchase-side e-Invoicing | Odoo | Was Odoo's strongest compliance argument — gone |
| Delivery aggregator integration | StoreHub | Was one of StoreHub's three biggest advantages — gone |

Net effect **favours Odoo**: the two Odoo strengths removed were speculative, while the
StoreHub strength removed was doing real work in its favour.

### The baseline was wrong

The comparison in §1–12 was StoreHub vs Odoo. For a booking-led business that is not the
real choice, because StoreHub has no booking engine — so the actual status quo is
**StoreHub plus a separate booking tool**. That split arrangement is scored below as its own
option, and it is the thing Odoo has to beat.

### Revised scorecard

Weights: use-case coverage rises to 35% (bookings originate the revenue); reliability and ease
of use fall to 10% each — a booked customer is a known customer, so an outage delays a
settlement rather than losing a sale, and a small tenured team absorbs a deeper interface more
easily than a high-turnover counter.

| Criterion | Weight | A: StoreHub | B: StoreHub + tool | C: Odoo |
|---|---:|---:|---:|---:|
| Use-case coverage | 35% | 5.0 | 7.0 | **9.0** |
| Malaysian compliance | 15% | **8.5** | 6.5 | 8.0 |
| Payment methods | 15% | **9.0** | 8.5 | 7.0 |
| Hassle | 15% | **8.5** | 6.0 | 4.5 |
| Reliability (offline) | 10% | **8.5** | **8.5** | 5.0 |
| Ease of use | 10% | **9.0** | 8.0 | 6.5 |
| **Weighted total** | 100% | **7.4** | **7.3** | **7.2** |

Three options within two-tenths of a point — a statistical tie. Odoo's payments score rises
from 6.0 to 7.0 versus §8, because most collection moves to online prepayment, a rail Malaysia
serves well (FPX, DuitNow, cards, e-wallets via Curlec/Razorpay, Fiuu or iPay88). The counter
remainder is still weaker than StoreHub. **Funding UPS + 4G failover + local hosting moves
Odoo's reliability from 5.0 to 7.0 and the total to 7.4 — level with staying put.**

### Why the recommendation is nonetheless to move

A tie normally goes to the incumbent, since switching costs are certain and benefits projected.
That does not apply here because **staying is not a stable position.** Option A caps how many
bookings the team can carry behind a manual diary; option B carries three costs that compound:

1. **The customer exists twice.** Booking tool holds appointment history; the till holds spend
   and loyalty. Neither holds both — so the business cannot see who its best clients are,
   which is the most valuable asset a repeat-visit business has.
2. **Deposits create a compliance seam.** Money is collected in the booking tool, outside the
   system that files e-Invoices. Whether a specific deposit is invoiceable at collection is a
   question for the client's tax agent; the structural exposure — takings in one system, filing
   in another — is the point, and it only matters if turnover puts them inside the mandate.
3. **Two settlements reconciled daily.** A permanent staff cost in neither subscription price,
   rising with volume.

Odoo is the only option whose score improves as the business grows.

### Four preconditions — if any fails, stay split and revisit in a year

1. **Prove the booking-to-till link on their data before signing**, and get in writing whether
   it is core product or an add-on module — that determines who fixes it at upgrade time.
   (Research for §12 indicated the POS bridge is a third-party module rather than core Odoo;
   the client instructed us to assume native, so this must be verified, not assumed.)
2. **Budget offline hardware into the project**, not after it. UPS, 4G failover, local hosting.
   This is the 7.2 → 7.4 difference and the only risk that can close the doors for an afternoon.
3. **Settle both payment rails up front** — online gateway for deposits, a decision for the
   counter remainder. Test the gateway against Odoo; do not assume a provider connects cleanly
   because it operates in Malaysia.
4. **Parallel-run through one full month-end close** before switching StoreHub off.

---

## Sources

- [StoreHub — e-Invoice Ready POS](https://www.storehub.com/my/einvoice)
- [StoreHub Care — e-Invoice Quick Start Guide to Compliance](https://care.storehub.com/en/articles/9614598-storehub-e-invoice-your-quick-start-guide-to-compliance)
- [StoreHub Care — Food Delivery Integrations (FoodPanda, ShopeeFood, GrabFood)](https://care.storehub.com/en/articles/6321017-how-to-get-started-with-food-delivery-integrations-foodpanda-shopeefood-grabfood)
- [StoreHub — POS System Malaysia](https://www.storehub.com/my/point-of-sale)
- [StoreHub — Integrations](https://www.storehub.com/my/integrations)
- [StoreHub Pay](https://www.storehubpay.com/)
- [StoreHub Pay — Chip & PIN mPOS Terminal](https://www.storehub.com/blog/storehub-pay-malaysia-first-chip-pin-mpos-terminal)
- [Odoo 19 Documentation — Malaysia fiscal localization](https://www.odoo.com/documentation/19.0/applications/finance/fiscal_localizations/malaysia.html)
- [Odoo 18 Documentation — Malaysia fiscal localization](https://www.odoo.com/documentation/18.0/applications/finance/fiscal_localizations/malaysia.html)
- [Odoo 19 Documentation — POS payment terminals](https://www.odoo.com/documentation/19.0/applications/sales/point_of_sale/payment_methods/terminals.html)
- [Odoo 19 Documentation — POS multi-employee management](https://www.odoo.com/documentation/19.0/applications/sales/point_of_sale/employee_login.html)
- [Odoo — MyInvois localization announcement](https://www.odoo.com/blog/odoo-news-5/odoo-localization-myinvois-integration-for-legal-compliance-in-malaysia-1551)
- [Odoo — Food delivery platform integration](https://www.odoo.com/food-delivery-platform-integration)
- [Odoo — Pricing](https://www.odoo.com/pricing)
- [Odoo Forum — POS offline mode](https://www.odoo.com/forum/help-1/can-odoo-pos-work-without-internet-offline-mode-without-custom-module-303143)
- [Can Odoo 18 POS Work Offline? — Netilligence](https://www.netilligence.ae/blogs/can-odoo-18-pos-work-offline-understanding-offline-mode/)
- [ClearTax — e-Invoicing Malaysia phases and timelines](https://www.cleartax.com/my/en/different-phases-implementation-timelines-einvoicing-malaysia)
- [ClearTax — e-Invoicing in Malaysia 2026](https://www.cleartax.com/my/en/e-invoicing-malaysia)
- [Malay Mail — IRB exempts businesses below RM500,000, delays RM1m–RM5m group](https://www.malaymail.com/news/malaysia/2025/06/06/irb-malaysia-exempts-businesses-below-rm500000-from-e-invoicing-delays-mandate-for-rm1m-to-rm5m-group-to-2026/179391)
- [Sovos — Malaysia mandatory e-invoicing exemption threshold increased](https://sovos.com/regulatory-updates/vat/malaysia-mandatory-e-invoicing-exemption-threshold-increased/)
- [JomeInvoice — RM10,000 e-Invoice rule](https://jomeinvoice.my/article/rm10000-e-invoice-rule-malaysia/)
- [Crowe Malaysia — Latest e-Invoice implementation timeline](https://www.crowe.com/my/news/latest-e-invoice-implementation-timeline)
- [Boardroom — Malaysia's expanded SST from 1 July 2025](https://www.boardroomlimited.com/my/2025/06/17/malaysias-expanded-sales-and-services-tax-sst-takes-effect-on-1-july-2025/)
- [Stripe — Terminal country and currency availability](https://support.stripe.com/questions/stripe-terminal-country-and-currency-availability)
- [Stripe — Malaysia pricing](https://stripe.com/en-my/pricing)
- [Vulcan Post — DuitNow QR MDR for Malaysian SMEs](https://vulcanpost.com/850618/duitnow-qr-mdr-service-fee-malaysia-sme/)
- [software-listing.com — Best POS software for Malaysian retail and F&B SMEs 2026](https://software-listing.com/blog/best-pos-software-malaysian-retail-fnb-smes-2026)
