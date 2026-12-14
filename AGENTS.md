# Project guidance

- Use C++26 contracts (`pre`, `post`, `contract_assert`) for API preconditions and book-structure invariants; return invalid input and capacity limits as values.
- Do not repeat contract checks in private helpers without a reason.
