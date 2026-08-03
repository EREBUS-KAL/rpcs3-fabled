# StoreHub or Odoo POS — Evaluation for a Booking-Led Malaysian Business

**Prepared:** August 2026
**Business profile:** Booking-led operation with a walk-in counter retained. Single entity,
no B2B sales, no delivery-aggregator channel.
**Verdict:** **Move to Odoo POS — conditionally.** Four preconditions in §9. If any fails,
stay on the split arrangement and revisit in a year.

---

## 1. The question

Does the booking engine belong inside the till, or beside it?

That is the whole decision. Multi-entity accounting, B2B invoicing and delivery-app
integration are capabilities this business does not buy, so none of them earn either product
a point in this evaluation.

What matters is that **StoreHub has no booking engine.** Its service-business offering is
service menus, staff clock-ins, customer service history, loyalty and analytics. There is no
customer-facing booking page, no deposits, no automated reminders, and no scheduling of staff,
rooms or chairs. Odoo has all of that and settles the resulting appointment against the same
customer record as the sale.

**Assumption stated up front:** this evaluation treats the Odoo Appointments-to-POS link as
native — customer books online, pays a deposit, the appointment reaches the POS, the balance
settles at the counter. Public documentation indicates that bridge is currently a third-party
App Store module rather than core Odoo, so §9 makes verifying it a precondition rather than a
detail.

---

## 2. The three options

The comparison is not simply StoreHub against Odoo. Because StoreHub cannot take bookings, a
booking-led business running it is necessarily running a second product alongside — so that
split arrangement is a real option and is scored as one.

| | Option A: StoreHub alone | Option B: StoreHub + booking tool | Option C: Odoo POS |
|---|---|---|---|
| How bookings work | Phone, message, paper diary | Booking product handles diary and deposits | Native, on the same record as the sale |
| Customer record | One, but no appointment history | Two, neither complete | One, complete |
| Reconciliation | None | Two settlements, matched daily | None |
| **Score** | **7.4** | **7.3** | **7.2** (7.4 with offline hardware funded) |

---

## 3. Scorecard

Use-case coverage carries 35% because the booking engine is where revenue is originated.
Reliability and ease of use carry 10% each — a booked customer is a known customer, so an
outage delays a settlement rather than losing a sale, and a small tenured team absorbs a deeper
interface more easily than a high-turnover counter would. The weights are stated so they can be
argued with; a different weighting gives a different order.

| Criterion | Weight | A: StoreHub | B: StoreHub + tool | C: Odoo |
|---|---:|---:|---:|---:|
| Use-case coverage | 35% | 5.0 | 7.0 | **9.0** |
| Malaysian regulatory compliance | 15% | **8.5** | 6.5 | 8.0 |
| Payment methods | 15% | **9.0** | 8.5 | 7.0 |
| Hassle — setup, migration, upkeep | 15% | **8.5** | 6.0 | 4.5 |
| Reliability — offline and power | 10% | **8.5** | **8.5** | 5.0 |
| Ease of use — your team | 10% | **9.0** | 8.0 | 6.5 |
| **Weighted total** | 100% | **7.4** | **7.3** | **7.2** |

Three options inside two-tenths of a point: a statistical tie. §8 explains why it nonetheless
resolves toward moving.

---

## 4. Malaysian regulatory compliance — A 8.5 / B 6.5 / C 8.0

### The rules that apply

| Phase | Turnover band | Mandatory from | Grace period ended |
|---|---|---|---|
| 1 | > RM100m | 1 Aug 2024 | 31 Jan 2025 |
| 2 | RM25m–RM100m | 1 Jan 2025 | 30 Jun 2025 |
| 3 | RM5m–RM25m | 1 Jul 2025 | 31 Dec 2025 |
| 4 | RM1m–RM5m | 1 Jan 2026 | 30 Jun 2026 |

Three points matter more than the table:

1. **Under RM1m annual turnover is fully exempt.** The threshold rose from RM500k to RM1m
   effective 1 January 2026 and the planned Phase 5 was cancelled. If this business is under
   RM1m, this whole section drops in weight and the deposits seam in §8 stops being a
   compliance issue.
2. **Any single transaction above RM10,000 needs its own individual e-Invoice** since
   1 January 2026. It cannot be swept into a monthly consolidation, and no relaxation period
   ever covered this.
3. **SST is separate.** F&B service tax registers at RM1.5m turnover at 6%; most other services
   at RM500k at 8%. Neither product files the SST-02 for you.

### StoreHub (8.5)

Purpose-built for LHDN. Appoint StoreHub as intermediary on MyTax once and submissions, credit
notes and refunds run automatically, with unrequested transactions consolidated and filed
monthly. The receipt QR lets the customer key their own TIN and receive a validated e-Invoice
in about 30 seconds — no cashier data entry, no queue.

Watch items: the 72-hour cancellation window after approval; refunds must go through the POS
refund function or LHDN never sees them; StoreHub's public documentation does not address the
RM10,000 rule, so confirm it in writing if relevant.

### StoreHub + booking tool (6.5)

The weak option. Deposits collected in the booking tool are revenue received outside the
system that files e-Invoices, and StoreHub's automation only knows what passes through
StoreHub. Whether a specific deposit is invoiceable at collection is a question for the
client's tax agent — but the structural exposure, takings in one system and filing in another,
has to be closed deliberately rather than discovered in an audit.

### Odoo (8.0)

Official MyInvois integration via `l10n_my_edi`, with `l10n_my_edi_pos` adding individual and
consolidated e-Invoices plus refund notes from the POS. Deposits and settlements sit in the
same ledger, so there is no seam.

Costs: setup is a project — company TIN, five-digit MSIC code, customs tariff codes on goods,
service type codes on services, tax-type mapping, exemption reasons, and registering Odoo as
intermediary on MyTax. Consolidated invoicing is a periodic date-range action rather than fully
hands-off, though at booking-led transaction volumes that is a few clicks a month. There is no
customer self-service portal, but with booked customers the TIN can be captured at booking
time, which largely neutralises StoreHub's queue advantage.

---

## 5. Reliability — A 8.5 / B 8.5 / C 5.0

**StoreHub** is offline-first. Auto-offline keeps the register selling when the network drops
and syncs on reconnect; tablets run on their own batteries. Stock and new products will not
update until sync, and card terminals still need connectivity — true of every provider.

**Odoo** has an architectural limitation, not a bug. A POS session **cannot be opened while
offline** — if the line is down at opening, trading cannot start. An already-open session
continues. Offline orders sit in browser local storage and can be lost if the browser or
device is mishandled. Automatic receipt printing may not work offline.

Booking-led operation softens this: you know who is coming and can settle late. It does not
remove it. Mitigation is hardware, not configuration — UPS on till and router, 4G failover,
local or on-premise hosting, and a dedicated locked-down device rather than a shared browser.
**With those funded, Odoo's score here moves from 5.0 to 7.0 and its total to 7.4.** This is
the largest single lever in the scorecard.

---

## 6. Payment methods — A 9.0 / B 8.5 / C 7.0

For a booking-led business the collection splits in two, and the two products are strong in
different halves.

**Deposits and prepayment, taken online.** Well served in Malaysia — FPX, DuitNow, cards and
e-wallets through Curlec by Razorpay, Fiuu or iPay88. Odoo ships a native Razorpay provider and
Curlec is Razorpay's Malaysian arm, which would give a single local rail; whether the native
module works against a Curlec merchant account is **unverified and should be tested**, not
assumed. iPay88 and Fiuu have App Store modules.

**The counter remainder.** StoreHub wins clearly. StoreHub Pay covers cards with DuitNow QR,
MyDebit and the local e-wallets on the same till, so nothing is keyed twice. Odoo's native
terminal list — Adyen, Stripe, Ingenico, Worldline, Razorpay, SIX and others — includes Stripe
Terminal, which is officially available in Malaysia in MYR, so integrated cards are genuinely
achievable. But Stripe's published Malaysian rate is 3% + RM1.00, above local acquiring, and
Stripe Terminal does not cover DuitNow QR, MyDebit or local e-wallets. Expect a second device
beside the till for walk-ins.

Indicative StoreHub Pay figures for budgeting: historically ~1.9% credit and ~1.2% debit, now
volume-quoted, with an RM50/month terminal charge if monthly card volume falls below RM5,000.
Confirm against actual volume.

---

## 7. Hassle and use-case coverage — hassle A 8.5 / B 6.0 / C 4.5; coverage A 5.0 / B 7.0 / C 9.0

**StoreHub** is live in days to two weeks with local onboarding, support 08:30–22:30 365 days
in local languages, and automatic updates. It scores 5.0 on coverage because it handles the
transaction end completely but cannot originate a booking at all.

**The split arrangement** covers the function at the cost of two vendors, two subscriptions and
a daily reconciliation that never appears in either price and grows with volume.

**Odoo** realistically needs a partner: four to twelve weeks and a five-figure ringgit
implementation, then version upgrades every two to three years as projects of their own.
Against that, cashiers cost nothing — staff log in by badge or PIN as employee records, not
licensed users, so only back-office people consume a seat. Licence guide: Standard ~USD 31.10
and Custom ~USD 61.00 per user/month billed yearly at list; Odoo prices by geography, so ask
for the Malaysian price list.

Migration is its own line: exporting products, customers and loyalty balances; rebuilding the
catalogue; re-appointing the intermediary on MyTax; renegotiating card acquiring; retraining
the team while the diary still has to run; and parallel-running through a month-end close.

---

## 8. Why a tie resolves toward moving

On a two-tenths spread a tie would normally go to the incumbent, because switching costs are
certain while benefits are projected. That does not apply here, because **staying is not a
stable position.**

Option A caps how many bookings the team can carry behind a manual diary. Option B carries
three costs that compound with growth:

1. **The customer exists twice, and neither copy is complete.** The booking tool holds
   appointment and no-show history; the till holds spend and loyalty balance. Nothing holds
   both — so the business cannot see who its best clients are, which for a repeat-visit
   business is the most valuable thing it owns.
2. **Deposits create a compliance seam** (see §4), live only if turnover puts the business
   inside the mandate.
3. **Two settlements reconciled by hand every day** — a permanent staff cost in neither
   subscription price, rising with volume.

A scorecard is a photograph. It cannot show that option B gets worse with every stylist, room,
package and repeat client added, while option C absorbs all of it without changing shape.
Migration is a cost paid once; running two systems is a cost paid daily.

**Odoo is the only option whose score improves as the business grows.**

---

## 9. Preconditions — if any fails, stay split and revisit in a year

The margin is too thin to move on enthusiasm. Treat all four as gates.

1. **Prove the booking-to-till link on your own data before signing.** Have the partner
   demonstrate a booking taken online, a deposit collected, and the balance settled at the
   counter on one customer record. Get in writing whether that link is core product or an
   add-on module — the answer determines who fixes it at upgrade time.
2. **Budget the offline hardware into the project, not after it.** UPS on till and router, 4G
   failover, local hosting if the connection is unreliable. This is the difference between 7.2
   and 7.4, and the only risk here that can close the doors for an afternoon.
3. **Settle both payment rails up front.** An online gateway for deposits and a decision for
   the counter remainder. Test the gateway against Odoo; do not assume a provider connects
   cleanly because it operates in Malaysia.
4. **Parallel-run through one full month-end close.** Do not switch StoreHub off until a
   consolidated e-Invoice has filed correctly from Odoo. Cheapest insurance in the project.

---

## 10. Open questions

1. Annual turnover against the RM1m e-Invoice exemption — decides whether the deposits seam is
   a compliance issue or an accounting nuisance.
2. Whether a booking tool is already in use, and what it costs in subscription and in daily
   reconciliation time.
3. Whether any single transaction exceeds RM10,000.
4. Team size and how many resources need scheduling — staff, rooms, chairs, equipment. Drives
   both the licence maths and how much the resource calendar is worth.

---

## Sources

- [StoreHub — e-Invoice Ready POS](https://www.storehub.com/my/einvoice)
- [StoreHub Care — e-Invoice Quick Start Guide to Compliance](https://care.storehub.com/en/articles/9614598-storehub-e-invoice-your-quick-start-guide-to-compliance)
- [StoreHub — POS for Service Businesses](https://www.storehub.com/my/service)
- [StoreHub — POS System Malaysia](https://www.storehub.com/my/point-of-sale)
- [StoreHub Pay](https://www.storehubpay.com/)
- [StoreHub Pay — Chip & PIN mPOS Terminal](https://www.storehub.com/blog/storehub-pay-malaysia-first-chip-pin-mpos-terminal)
- [Odoo 19 Documentation — Malaysia fiscal localization](https://www.odoo.com/documentation/19.0/applications/finance/fiscal_localizations/malaysia.html)
- [Odoo 19 Documentation — Appointments](https://www.odoo.com/documentation/19.0/applications/productivity/appointments.html)
- [Odoo — Appointments features](https://www.odoo.com/app/appointments-features)
- [Odoo 19 Documentation — POS payment terminals](https://www.odoo.com/documentation/19.0/applications/sales/point_of_sale/payment_methods/terminals.html)
- [Odoo 19 Documentation — POS multi-employee management](https://www.odoo.com/documentation/19.0/applications/sales/point_of_sale/employee_login.html)
- [Odoo — MyInvois localization announcement](https://www.odoo.com/blog/odoo-news-5/odoo-localization-myinvois-integration-for-legal-compliance-in-malaysia-1551)
- [Odoo — Pricing](https://www.odoo.com/pricing)
- [Can Odoo 18 POS Work Offline? — Netilligence](https://www.netilligence.ae/blogs/can-odoo-18-pos-work-offline-understanding-offline-mode/)
- [Odoo Forum — POS offline mode](https://www.odoo.com/forum/help-1/can-odoo-pos-work-without-internet-offline-mode-without-custom-module-303143)
- [ClearTax — e-Invoicing Malaysia phases and timelines](https://www.cleartax.com/my/en/different-phases-implementation-timelines-einvoicing-malaysia)
- [Sovos — Malaysia e-invoicing exemption threshold increased](https://sovos.com/regulatory-updates/vat/malaysia-mandatory-e-invoicing-exemption-threshold-increased/)
- [Malay Mail — IRB exempts businesses below RM500,000, delays RM1m–RM5m group](https://www.malaymail.com/news/malaysia/2025/06/06/irb-malaysia-exempts-businesses-below-rm500000-from-e-invoicing-delays-mandate-for-rm1m-to-rm5m-group-to-2026/179391)
- [JomeInvoice — RM10,000 e-Invoice rule](https://jomeinvoice.my/article/rm10000-e-invoice-rule-malaysia/)
- [Crowe Malaysia — Latest e-Invoice implementation timeline](https://www.crowe.com/my/news/latest-e-invoice-implementation-timeline)
- [Boardroom — Malaysia's expanded SST from 1 July 2025](https://www.boardroomlimited.com/my/2025/06/17/malaysias-expanded-sales-and-services-tax-sst-takes-effect-on-1-july-2025/)
- [Stripe — Terminal country and currency availability](https://support.stripe.com/questions/stripe-terminal-country-and-currency-availability)
- [Stripe — Malaysia pricing](https://stripe.com/en-my/pricing)
- [Razorpay Curlec — Malaysia](https://curlec.com/)
- [Vulcan Post — DuitNow QR MDR for Malaysian SMEs](https://vulcanpost.com/850618/duitnow-qr-mdr-service-fee-malaysia-sme/)
