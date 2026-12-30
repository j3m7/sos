// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Julio Martinez
//
// src/mail/limit.c: the words of the mail reader's limit, checked and matched against a message.

#include <stdio.h>
#include <string.h>

#include "mail/imap.h"
#include "mail/limit.h"
#include "test.h"

static mail_limit_match_t match(const char *text, unsigned flags, bool deleted, bool tagged,
                                const char *from, const char *subject) {
    mail_summary_t sum = {0};
    bool reads;
    CHECK(mail_limit_check(text, &reads) == NULL);
    if (from) {
        snprintf(sum.from, sizeof(sum.from), "%s", from);
        snprintf(sum.subject, sizeof(sum.subject), "%s", subject);
    }
    mail_limit_msg_t m = {.flags = flags, .deleted = deleted, .tagged = tagged,
                          .s = from ? &sum : NULL};
    return mail_limit_match(text, &m);
}

TEST(each_word_of_a_limit_has_to_hold) {
    static const struct {
        const char *text;
        bool yes;
    } on_ana[] = {                              // from "Ana Paz", subject "Lunch on Friday"
        {"", true}, {"  ", true}, {"ana", true}, {"ANA", false}, {"Ana", true}, {"lunch", true},
        {"ana lunch", true}, {"ana dinner", false}, {" ana   friday ", true}, {"ana\tpaz", true},
        {"~f ana", true}, {"~f lunch", false}, {"~s lunch", true}, {"~s ana", false},
        {"~f paz ~s fri", true}, {"paz ~F", true}, {"paz ~F ~A", false}, {"~N", false},
        {"a paz", true}, {"Lunch on", true}, {"friday!", false}, {"~s ~N", false},
    };
    for (unsigned i = 0; i < sizeof(on_ana) / sizeof(on_ana[0]); i++) {
        mail_limit_match_t is = match(on_ana[i].text, IMAP_FLAG_SEEN | IMAP_FLAG_FLAGGED, false,
                                      false, "Ana Paz", "Lunch on Friday");
        if (is != (on_ana[i].yes ? MAIL_LIMIT_YES : MAIL_LIMIT_NO))
            printf("limit \"%s\"\n", on_ana[i].text);
        CHECK_EQ(is, on_ana[i].yes ? MAIL_LIMIT_YES : MAIL_LIMIT_NO);
    }
    CHECK_EQ(match("~N", 0, false, false, NULL, NULL), MAIL_LIMIT_YES);
    CHECK_EQ(match("~A", IMAP_FLAG_ANSWERED, false, false, NULL, NULL), MAIL_LIMIT_YES);
    CHECK_EQ(match("~D", 0, false, true, NULL, NULL), MAIL_LIMIT_NO);
    CHECK_EQ(match("~D", 0, true, false, NULL, NULL), MAIL_LIMIT_YES);
    CHECK_EQ(match("~T", 0, false, true, NULL, NULL), MAIL_LIMIT_YES);
    CHECK_EQ(match("~T", 0, true, false, NULL, NULL), MAIL_LIMIT_NO);
    // Without a summary text can't hold, and only that keeps it out.
    CHECK_EQ(match("ana ~N", 0, false, false, NULL, NULL), MAIL_LIMIT_NO_SUMMARY);
    CHECK_EQ(match("ana ~N", IMAP_FLAG_SEEN, false, false, NULL, NULL), MAIL_LIMIT_NO);
    CHECK_EQ(match("~s ~N", 0, false, false, "x", "a ~N b"), MAIL_LIMIT_YES);   // text after ~s
    CHECK_EQ(match("x", 0, false, false, "", ""), MAIL_LIMIT_NO);

    static const char *const bad[] = {"~", "~x", "~n", "~f", "~s ", "ana ~", "~NF", "~fana", "~~"};
    bool reads;
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++)
        CHECK(mail_limit_check(bad[i], &reads) != NULL);
    CHECK(!mail_limit_check("~N ~T", &reads) && !reads);
    CHECK(!mail_limit_check("~N ~f a", &reads) && reads);
    char most[MAIL_LIMIT_MAX + 2];
    memset(most, 'a', sizeof(most) - 1);
    most[MAIL_LIMIT_MAX + 1] = '\0';
    CHECK(mail_limit_check(most, &reads) != NULL);
    most[MAIL_LIMIT_MAX] = '\0';
    CHECK(mail_limit_check(most, &reads) == NULL);
}

// The whole look, its steps counted.

TEST_MAIN(
    RUN(each_word_of_a_limit_has_to_hold);
)
